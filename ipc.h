#ifndef IPC_H
#define IPC_H

#include <stdint.h>
#include <zmq.h>

#define MAX_NODES 64
#define MAX_NUMBERS 100000000

enum { PING, EXEC };
enum { OK, BAD_INPUT, OVERFLOW, UNAVAILABLE };

typedef struct {
    int request, command, status, id;
    int depth, step, reply;
    int route[MAX_NODES];
    int64_t sum;
} Packet;

typedef struct Peer Peer;
typedef struct {
    void *context, *inbox;
    const char *directory;
    Peer *peers;
} Mailbox;

int open_mailbox(Mailbox *box, const char *directory, int token);
void close_mailbox(Mailbox *box, int token);
int send_packet(Mailbox *box, int token, zmq_msg_t *message);
int receive_packet(Mailbox *box, zmq_msg_t *message, Packet *packet);
void send_back(Mailbox *box, Packet *packet);

#endif
