//ps aux | grep defunct
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <ctype.h>

#include <sys/types.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <sys/wait.h>
#include <signal.h>
#include <pthread.h>
#include "utils.h"
#include "protocol.h"

#define MAX_CLIENTS 4

// Structure pour un client
struct client {
    char pseudo[PSEUDO_SIZE];
    int socket;
    // autres ...
};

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
    int slot;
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

// nombre max de clients qui peuvent se connecter et une structure pour les gérer
#define MAX_CLIENTS 4
struct client all_clients[MAX_CLIENTS];
pthread_cond_t client_cond = PTHREAD_COND_INITIALIZER;
int client_sockets[MAX_CLIENTS];
int client_ready = 0;
int current_client_index = 0;

void *handle_client_thread(void *arg) {
    int thread_id = *(int*)arg;
    int client_socket;
    
    while(1) {
        // Attendre un nouveau client à traiter
        pthread_mutex_lock(&clients_mutex);
        while (!client_ready || client_sockets[thread_id] == -1) {
            pthread_cond_wait(&client_cond, &clients_mutex);
        }
        client_socket = client_sockets[thread_id];
        client_sockets[thread_id] = -1;  // Marquer comme traité
        client_ready = 0;  // Réinitialiser le signal
        pthread_mutex_unlock(&clients_mutex);
        // Traiter le client
        char buffer[PSEUDO_SIZE]; 
        // Lire le pseudo du client
        if (recv(client_socket, buffer, PSEUDO_SIZE, 0) <= 0) {
            close(client_socket);
            continue;
        }
        buffer[PSEUDO_SIZE - 1] = '\0';
        pthread_mutex_lock(&clients_mutex);
        int index = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (all_clients[i].socket == 0) {
                all_clients[i].socket = client_socket;
                strcpy(all_clients[i].pseudo, buffer);
                index = i;
                break;
            }
        }
        pthread_mutex_unlock(&clients_mutex);
        if (index == -1) {
            printf("Max clients atteint, connexion refusée\n");
            close(client_socket);
            continue;
        }
        struct message msg;
        while (recv(client_socket, &msg, sizeof(msg), 0) > 0) {
            msg.msg[strcspn(msg.msg, "\n")] = 0;
            broadcast_message(buffer, msg.msg);
        }
        // Client déconnecté
        pthread_mutex_lock(&clients_mutex);
        all_clients[index].socket = 0;
        memset(all_clients[index].pseudo, 0, PSEUDO_SIZE);
        pthread_mutex_unlock(&clients_mutex);
        close(client_socket);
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

    //pid_t pid; //pid
    //struct sigaction sa; //sigaction
  
    if (argc < 2)
        USR_ERR("usage: server [-v] <port>");

    while ((opt = getopt(argc, argv, "v")) != -1) {
        if (opt == 'v') verbose = 1;
        else USR_ERR("usage: server [-v] <port>");
    }

    if (optind >= argc) USR_ERR("Missing port. Usage: server [-v] <port>");
        
    myport = atoi(argv[optind]);
  
    base_sd = init_sd(myport);

    //Changer le signal handler avec la struct
    //Mise en place d'un signal handler
    sa.sa_handler = handle ;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask) ;
    sigaction(SIGCHLD, &sa, NULL) ; // Signal handler

    while (!err) {
        addrlen = sizeof(c_add);
        curr_sd = accept(base_sd, (struct sockaddr *)&c_add, &addrlen);
        if (curr_sd < 0)
            SYS_ERR("Accept failed!");
        
        PRINT("Client connected\n");
        
        // Vérifier s'il y a un slot disponible pour ce client
        pthread_mutex_lock(&clients_mutex);
        int slot_available = 0;
        int slot_id = -1;
        
        // Vérifier s'il y a de la place dans all_clients
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (all_clients[i].socket == 0) {
                slot_available = 1;
                break;
            }
        }
        if (slot_available) {
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (client_sockets[i] == -1) {
                    client_sockets[i] = curr_sd;
                    slot_id = i;
                    client_ready = 1;
                    break;
                }
            }
        }
        
        if (slot_id != -1) {
            // Signaler qu'un client est prêt à être traité
            pthread_cond_signal(&client_cond);
            pthread_mutex_unlock(&clients_mutex);
        } else {
            // Pas de slot disponible
            pthread_mutex_unlock(&clients_mutex);
            printf("Max clients atteint, connexion refusée\n");
            close(curr_sd);
        }
    }
    
    close(base_sd);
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

// Diffuser un message à tous les clients
void broadcast_message(struct message *msg, int sender_socket) {
    int i;
    
    pthread_mutex_lock(&clients_mutex);
    
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (all_clients[i].active && all_clients[i].socket != -1) {
            write(all_clients[i].socket, msg, sizeof(struct message));
        }
    }
    
    pthread_mutex_unlock(&clients_mutex);
}

void do_service(int sd)
{
    int i, l=1;
    char buffer[MSG_SIZE];

    struct message msg;
    bzero(&msg, sizeof(msg)); // just to avoid writing uninitialized data in the socket
 
    // first read the pseudo
    int r = read(sd, buffer, PSEUDO_SIZE);
    if (r < 0) SYS_ERR("Error in reading from the socket");

    buffer[r] = 0;
    char mypseudo[PSEUDO_SIZE];
    strcpy(mypseudo, buffer);
    PRINT("Received pseudo %s\n", mypseudo);
    
    //mutex to access data

    do {
        l = read(sd, &msg, sizeof(msg));
        if (l == 0) break;
        strcpy(buffer, msg.msg);
        PRINT("Server: received %s\n", buffer);

        i = 0;
        while (buffer[i] != '\0') {
            buffer[i] = toupper(buffer[i]);
            i++;
        }
        PRINT("Server: sending %s\n", buffer);

        strcpy(msg.pseudo, mypseudo);
        strcpy(msg.msg, buffer);
        
        write(sd, &msg, sizeof(msg)); //broadcast
    } while (1);

    //mutex to disconnect
}
