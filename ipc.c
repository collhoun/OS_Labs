#include "ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct Peer
{
    int token;
    void *socket;
    Peer *next;
};

static void address(char path[128], const Mailbox *box, int token)
{
    snprintf(path, 128, "ipc://%s/%d", box->directory, token);
}

int open_mailbox(Mailbox *box, const char *directory, int token)
{
    *box = (Mailbox){.directory = directory, .context = zmq_ctx_new()};
    if (!box->context)
        return -1;
    box->inbox = zmq_socket(box->context, ZMQ_PULL);
    if (!box->inbox)
        return -1;
    char path[128];
    address(path, box, token);
    return zmq_bind(box->inbox, path);
}

void close_mailbox(Mailbox *box, int token)
{
    while (box->peers)
    {
        Peer *peer = box->peers;
        box->peers = peer->next;
        zmq_close(peer->socket);
        free(peer);
    }
    if (box->inbox)
        zmq_close(box->inbox);
    if (box->context)
        zmq_ctx_term(box->context);

    char path[128];
    address(path, box, token);
    unlink(path + 6); /* Skip "ipc://". */
}

int send_packet(Mailbox *box, int token, zmq_msg_t *message)
{
    Peer *peer = box->peers;
    while (peer && peer->token != token)
        peer = peer->next;
    if (!peer)
    {
        peer = malloc(sizeof(*peer));
        if (!peer)
            return -1;
        peer->socket = zmq_socket(box->context, ZMQ_PUSH);
        if (!peer->socket)
        {
            free(peer);
            return -1;
        }
        int linger = 0, queue_size = 16;
        zmq_setsockopt(peer->socket, ZMQ_LINGER, &linger, sizeof(linger));
        zmq_setsockopt(peer->socket, ZMQ_SNDHWM, &queue_size, sizeof(queue_size));
        char path[128];
        address(path, box, token);
        if (zmq_connect(peer->socket, path) < 0)
        {
            zmq_close(peer->socket);
            free(peer);
            return -1;
        }
        peer->token = token;
        peer->next = box->peers;
        box->peers = peer;
    }
    return zmq_msg_send(message, peer->socket, ZMQ_DONTWAIT) < 0 ? -1 : 0;
}

/* The caller always closes the message, even if receive_packet returns 0. */
int receive_packet(Mailbox *box, zmq_msg_t *message, Packet *packet)
{
    zmq_msg_init(message);
    if (zmq_msg_recv(message, box->inbox, ZMQ_DONTWAIT) < 0 ||
        zmq_msg_size(message) < sizeof(*packet))
        return 0;
    memcpy(packet, zmq_msg_data(message), sizeof(*packet));
    return packet->depth >= 1 && packet->depth <= MAX_NODES &&
           packet->step >= 0 && packet->step < packet->depth;
}

void send_back(Mailbox *box, Packet *packet)
{
    /* Replies follow the same route backwards. Token 0 is the controller. */
    int next = packet->step == 0 ? 0 : packet->route[--packet->step];
    packet->reply = 1;
    zmq_msg_t message;
    if (zmq_msg_init_size(&message, sizeof(*packet)) == 0)
    {
        memcpy(zmq_msg_data(&message), packet, sizeof(*packet));
        send_packet(box, next, &message);
        zmq_msg_close(&message);
    }
}
