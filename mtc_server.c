#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>

#include <sys/types.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <pthread.h>

#include "utils.h"
#include "protocol.h"

#define MAX_CLIENTS 4
#define MAX_GROUP_SIZE 4
#define MAX_MESSAGES 10

// Structure pour les messages dans le mode groupe
struct message_buffer {
    struct message messages[MAX_MESSAGES];
    int count;
};

// Structure pour un client
struct client {
    char pseudo[PSEUDO_SIZE];
    int socket;
    int active;  // 1 si le client est actif, 0 sinon
    int private_mode; // 1 si en mode privé, 0 sinon
    char private_target[PSEUDO_SIZE]; // Pseudo du destinataire en mode privé
    int group_mode; // Nombre de messages à grouper (1 = mode normal)
    struct message_buffer msg_buffer; // Buffer pour le mode groupe
};

// Statistiques du serveur
time_t start_time;
unsigned long message_count = 0;

// Tableau global de clients
struct client all_clients[MAX_CLIENTS];
int client_count = 0;

// Mutex pour protéger l'accès au tableau de clients
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;

// Condition variable pour signaler quand un slot est disponible
pthread_cond_t slot_available = PTHREAD_COND_INITIALIZER;

// Mutex et condition pour la file des sockets en attente
pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t socket_ready = PTHREAD_COND_INITIALIZER;
int socket_queue[MAX_CLIENTS];
int queue_front = 0;
int queue_rear = 0;
int queue_size = 0;

int init_sd(int myport);
void do_service(int sd);
void broadcast_message(struct message *msg, int sender_socket);
int find_free_slot();

static int verbose = 0;

#define PRINT(...)                         \
    do {                                   \
        if (verbose)                       \
            fprintf(stderr, __VA_ARGS__);  \
    } while (0)

void* client_thread(void* arg) {
    int client_sd;
    
    while (1) {
        // Attendre qu'un socket soit disponible
        pthread_mutex_lock(&queue_mutex);
        while (queue_size == 0) {
            pthread_cond_wait(&socket_ready, &queue_mutex);
        }
        
        // Récupérer le socket du client à traiter
        client_sd = socket_queue[queue_front];
        queue_front = (queue_front + 1) % MAX_CLIENTS;
        queue_size--;
        pthread_mutex_unlock(&queue_mutex);
        
        // Traiter le client
        do_service(client_sd);
        close(client_sd);
    }
    
    return NULL;
}

int main(int argc, char *argv[])
{
    struct sockaddr_in c_add;
    int base_sd, curr_sd;
    socklen_t addrlen;
    int myport;
    int err = 0;
    int opt;
    pthread_t worker_threads[MAX_CLIENTS];
  
    if (argc < 2)
        USR_ERR("usage: server [-v] <port>");

    while ((opt = getopt(argc, argv, "v")) != -1) {
        if (opt == 'v') verbose = 1;
        else USR_ERR("usage: server [-v] <port>");
    }

    if (optind >= argc) USR_ERR("Missing port. Usage: server [-v] <port>");
        
    myport = atoi(argv[optind]);
    
    // Enregistrer l'heure de démarrage
    start_time = time(NULL);
  
    base_sd = init_sd(myport);

    // Initialiser les structures client
    for (int i = 0; i < MAX_CLIENTS; i++) {
        all_clients[i].active = 0;
        all_clients[i].socket = -1;
        all_clients[i].private_mode = 0;
        all_clients[i].group_mode = 1;  // Mode normal par défaut
        all_clients[i].msg_buffer.count = 0;
    }
    
    // Créer les threads de travail avant la boucle principale
    for (int i = 0; i < MAX_CLIENTS; i++) {
        pthread_create(&worker_threads[i], NULL, client_thread, NULL);
    }

    while (!err) {
        addrlen = sizeof(c_add);
        curr_sd = accept(base_sd, CAST_ADDR(&c_add), &addrlen);
        if (curr_sd < 0)
            SYS_ERR("Accept failed!");

        PRINT("Client connected\n");
        
        // Ajouter le socket à la file d'attente
        pthread_mutex_lock(&queue_mutex);
        
        // Vérifier si la file n'est pas pleine
        if (queue_size < MAX_CLIENTS) {
            socket_queue[queue_rear] = curr_sd;
            queue_rear = (queue_rear + 1) % MAX_CLIENTS;
            queue_size++;
            pthread_cond_signal(&socket_ready);
        } else {
            // Si la file est pleine, fermer la connexion
            close(curr_sd);
            PRINT("Connection rejected: maximum clients reached\n");
        }
        
        pthread_mutex_unlock(&queue_mutex);
    }
    
    close(base_sd);
    return 0;
}

int init_sd(int myport)
{
    struct sockaddr_in my_addr;
    int sd;
    
    bzero(&my_addr, sizeof(struct sockaddr_in));
    my_addr.sin_family = AF_INET;
    my_addr.sin_port = htons(myport);
    my_addr.sin_addr.s_addr = INADDR_ANY;

    PRINT("Preparing socket\n");
    sd = socket(AF_INET, SOCK_STREAM, 0);
    if (sd < 0) SYS_ERR("Error in creating socket");
    
    if (bind(sd, CAST_ADDR(&my_addr), sizeof(my_addr)) < 0)
        SYS_ERR("Bind failed!");

    if (listen(sd, 5) < 0)
        SYS_ERR("listen failed!");
    
    PRINT("Server listening on port %d\n", myport);

    return sd;
}

void do_service(int sd)
{
    int i, l=1;
    char buffer[MSG_SIZE];
    int slot;
    struct message msg;
    bzero(&msg, sizeof(msg)); // just to avoid writing uninitialized data in the socket
 
    // first read the pseudo
    int r = read(sd, buffer, PSEUDO_SIZE);
    if (r < 0) {
        PRINT("Error reading pseudo\n");
        return;
    }

    buffer[r] = 0;
    
    // Get a slot for this client
    pthread_mutex_lock(&clients_mutex);
    slot = find_free_slot();
    if (slot == -1) {
        // No slot available
        pthread_mutex_unlock(&clients_mutex);
        return;
    }
    
    strcpy(all_clients[slot].pseudo, buffer);
    all_clients[slot].socket = sd;
    all_clients[slot].active = 1;
    all_clients[slot].private_mode = 0;
    all_clients[slot].group_mode = 1;
    all_clients[slot].msg_buffer.count = 0;
    client_count++;
    pthread_mutex_unlock(&clients_mutex);
            
    do {
        l = read(sd, &msg, sizeof(msg));
        if (l <= 0) break;
        strcpy(buffer, msg.msg);
        PRINT("Server: received %s\n", buffer);
        
        // Vérifier si c'est une commande
        if (buffer[0] == '[') {
            struct message sys_msg;
            char response[MSG_SIZE];
            strcpy(sys_msg.pseudo, "<SYS>");
            
            pthread_mutex_lock(&clients_mutex);
            
            // Commande [stats]
            if (strcmp(buffer, "[stats]") == 0) {
                time_t now = time(NULL);
                struct tm *start_tm = localtime(&start_time);
                
                // Format: yyyy-mm-dd hh:mm n
                sprintf(response, "%04d-%02d-%02d %02d:%02d %d",
                        start_tm->tm_year + 1900, start_tm->tm_mon + 1, start_tm->tm_mday,
                        start_tm->tm_hour, start_tm->tm_min, client_count);
                
                strcpy(sys_msg.msg, response);
                
                // Envoyer le message au client
                if (all_clients[slot].group_mode > 1) {
                    struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                    
                    if (msg_buffer->count < MAX_MESSAGES) {
                        memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                        msg_buffer->count++;
                        
                        if (msg_buffer->count >= all_clients[slot].group_mode) {
                            for (int i = 0; i < msg_buffer->count; i++) {
                                write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                            }
                            msg_buffer->count = 0;
                        }
                    }
                } else {
                    write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                }
            }
            // Commande [users]
            else if (strcmp(buffer, "[users]") == 0) {
                int first = 1;
                response[0] = '\0';
                
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (all_clients[i].active) {
                        if (!first) {
                            strcat(response, ",");
                        }
                        strcat(response, all_clients[i].pseudo);
                        first = 0;
                    }
                }
                
                strcpy(sys_msg.msg, response);
                
                // Envoyer le message au client
                if (all_clients[slot].group_mode > 1) {
                    struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                    
                    if (msg_buffer->count < MAX_MESSAGES) {
                        memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                        msg_buffer->count++;
                        
                        if (msg_buffer->count >= all_clients[slot].group_mode) {
                            for (int i = 0; i < msg_buffer->count; i++) {
                                write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                            }
                            msg_buffer->count = 0;
                        }
                    }
                } else {
                    write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                }
            }
            // Commande [private] user
            else if (strncmp(buffer, "[private] ", 10) == 0) {
                char *target = buffer + 10;
                int target_found = 0;
                
                // Recherche du client cible
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (all_clients[i].active && strcmp(all_clients[i].pseudo, target) == 0) {
                        target_found = 1;
                        break;
                    }
                }
                
                if (!target_found) {
                    sprintf(response, "Error: user %s not found.", target);
                    strcpy(sys_msg.msg, response);
                    
                    // Envoyer le message au client
                    if (all_clients[slot].group_mode > 1) {
                        struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                        
                        if (msg_buffer->count < MAX_MESSAGES) {
                            memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                            msg_buffer->count++;
                            
                            if (msg_buffer->count >= all_clients[slot].group_mode) {
                                for (int i = 0; i < msg_buffer->count; i++) {
                                    write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                                }
                                msg_buffer->count = 0;
                            }
                        }
                    } else {
                        write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                    }
                } else {
                    // Activer le mode privé pour ce client
                    all_clients[slot].private_mode = 1;
                    strcpy(all_clients[slot].private_target, target);
                    
                    sprintf(response, "Now in private mode with %s", target);
                    strcpy(sys_msg.msg, response);
                    
                    // Envoyer le message au client
                    if (all_clients[slot].group_mode > 1) {
                        struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                        
                        if (msg_buffer->count < MAX_MESSAGES) {
                            memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                            msg_buffer->count++;
                            
                            if (msg_buffer->count >= all_clients[slot].group_mode) {
                                for (int i = 0; i < msg_buffer->count; i++) {
                                    write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                                }
                                msg_buffer->count = 0;
                            }
                        }
                    } else {
                        write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                    }
                }
            }
            // Commande [public]
            else if (strcmp(buffer, "[public]") == 0) {
                all_clients[slot].private_mode = 0;
                strcpy(sys_msg.msg, "Now in public mode");
                
                // Envoyer le message au client
                if (all_clients[slot].group_mode > 1) {
                    struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                    
                    if (msg_buffer->count < MAX_MESSAGES) {
                        memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                        msg_buffer->count++;
                        
                        if (msg_buffer->count >= all_clients[slot].group_mode) {
                            for (int i = 0; i < msg_buffer->count; i++) {
                                write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                            }
                            msg_buffer->count = 0;
                        }
                    }
                } else {
                    write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                }
            }
            // Commande [groupe] n
            else if (strncmp(buffer, "[groupe] ", 9) == 0) {
                int n = atoi(buffer + 9);
                
                if (n <= 0 || n > MAX_GROUP_SIZE) {
                    strcpy(sys_msg.msg, "Error : [groupe] parameter must be between 1 and 4.");
                    
                    // Envoyer le message au client
                    if (all_clients[slot].group_mode > 1) {
                        struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                        
                        if (msg_buffer->count < MAX_MESSAGES) {
                            memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                            msg_buffer->count++;
                            
                            if (msg_buffer->count >= all_clients[slot].group_mode) {
                                for (int i = 0; i < msg_buffer->count; i++) {
                                    write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                                }
                                msg_buffer->count = 0;
                            }
                        }
                    } else {
                        write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                    }
                } else {
                    all_clients[slot].group_mode = n;
                    all_clients[slot].msg_buffer.count = 0;  // Réinitialiser le buffer
                    
                    sprintf(response, "Now in group mode, receiving %d messages at a time", n);
                    strcpy(sys_msg.msg, response);
                    
                    // Envoyer le message au client
                    if (all_clients[slot].group_mode > 1) {
                        struct message_buffer *msg_buffer = &all_clients[slot].msg_buffer;
                        
                        if (msg_buffer->count < MAX_MESSAGES) {
                            memcpy(&msg_buffer->messages[msg_buffer->count], &sys_msg, sizeof(struct message));
                            msg_buffer->count++;
                            
                            if (msg_buffer->count >= all_clients[slot].group_mode) {
                                for (int i = 0; i < msg_buffer->count; i++) {
                                    write(all_clients[slot].socket, &msg_buffer->messages[i], sizeof(struct message));
                                }
                                msg_buffer->count = 0;
                            }
                        }
                    } else {
                        write(all_clients[slot].socket, &sys_msg, sizeof(struct message));
                    }
                }
            }
            
            pthread_mutex_unlock(&clients_mutex);
        } else {
            strcpy(msg.pseudo, all_clients[slot].pseudo);
            strcpy(msg.msg, buffer);
            broadcast_message(&msg, sd);
        }
    } while (1);
    
    pthread_mutex_lock(&clients_mutex);
    PRINT("Client %s disconnected\n", all_clients[slot].pseudo);
    all_clients[slot].active = 0;
    all_clients[slot].socket = -1;
    client_count--;
    pthread_cond_signal(&slot_available);
    pthread_mutex_unlock(&clients_mutex);
}

// Trouver un slot libre dans le tableau des clients
int find_free_slot() {
    // Cette fonction doit être appelée avec le mutex verrouillé
    if (client_count >= MAX_CLIENTS) {
        return -1;  // Pas de slot disponible
    }
    
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!all_clients[i].active) {
            return i;
        }
    }
    
    return -1;  // Ne devrait jamais arriver si client_count < MAX_CLIENTS
}

// Diffuser un message à tous les clients selon les modes
void broadcast_message(struct message *msg, int sender_socket) {
    int sender_index = -1;
    
    pthread_mutex_lock(&clients_mutex);
    
    // Trouver l'index du client émetteur
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (all_clients[i].active && all_clients[i].socket == sender_socket) {
            sender_index = i;
            break;
        }
    }
    
    if (sender_index == -1) {
        pthread_mutex_unlock(&clients_mutex);
        return;
    }
    
    // Incrémenter le compteur de messages
    message_count++;
    
    if (all_clients[sender_index].private_mode) {
        // Mode privé - envoyer seulement au destinataire spécifié
        int target_index = -1;
        
        // Recherche du client cible par pseudo
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (all_clients[i].active && strcmp(all_clients[i].pseudo, all_clients[sender_index].private_target) == 0) {
                target_index = i;
                break;
            }
        }
        
        if (target_index != -1) {
            // Envoyer au destinataire
            if (all_clients[target_index].group_mode > 1) {
                struct message_buffer *buffer = &all_clients[target_index].msg_buffer;
                
                if (buffer->count < MAX_MESSAGES) {
                    memcpy(&buffer->messages[buffer->count], msg, sizeof(struct message));
                    buffer->count++;
                    
                    if (buffer->count >= all_clients[target_index].group_mode) {
                        for (int i = 0; i < buffer->count; i++) {
                            write(all_clients[target_index].socket, &buffer->messages[i], sizeof(struct message));
                        }
                        buffer->count = 0;
                    }
                }
            } else {
                write(all_clients[target_index].socket, msg, sizeof(struct message));
            }
        }
        
        // Et toujours renvoyer au sender
        if (all_clients[sender_index].group_mode > 1) {
            struct message_buffer *buffer = &all_clients[sender_index].msg_buffer;
            
            if (buffer->count < MAX_MESSAGES) {
                memcpy(&buffer->messages[buffer->count], msg, sizeof(struct message));
                buffer->count++;
                
                if (buffer->count >= all_clients[sender_index].group_mode) {
                    for (int i = 0; i < buffer->count; i++) {
                        write(all_clients[sender_index].socket, &buffer->messages[i], sizeof(struct message));
                    }
                    buffer->count = 0;
                }
            }
        } else {
            write(all_clients[sender_index].socket, msg, sizeof(struct message));
        }
    } else {
        // Mode public 
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (all_clients[i].active && all_clients[i].socket != -1) {
                // Mode privé
                if (all_clients[i].private_mode) {
                    if (strcmp(all_clients[i].private_target, msg->pseudo) == 0) {
                        if (all_clients[i].group_mode > 1) {
                            struct message_buffer *buffer = &all_clients[i].msg_buffer;
                            
                            if (buffer->count < MAX_MESSAGES) {
                                memcpy(&buffer->messages[buffer->count], msg, sizeof(struct message));
                                buffer->count++;
                                
                                if (buffer->count >= all_clients[i].group_mode) {
                                    for (int j = 0; j < buffer->count; j++) {
                                        write(all_clients[i].socket, &buffer->messages[j], sizeof(struct message));
                                    }
                                    buffer->count = 0;
                                }
                            }
                        } else {
                            write(all_clients[i].socket, msg, sizeof(struct message));
                        }
                    }
                } else {

                    if (all_clients[i].group_mode > 1) {
                        struct message_buffer *buffer = &all_clients[i].msg_buffer;
                        
                        if (buffer->count < MAX_MESSAGES) {
                            memcpy(&buffer->messages[buffer->count], msg, sizeof(struct message));
                            buffer->count++;
                            if (buffer->count >= all_clients[i].group_mode) {
                                for (int j = 0; j < buffer->count; j++) {
                                    write(all_clients[i].socket, &buffer->messages[j], sizeof(struct message));
                                }
                                buffer->count = 0;
                            }
                        }
                    } else {
                        write(all_clients[i].socket, msg, sizeof(struct message));
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&clients_mutex);
}