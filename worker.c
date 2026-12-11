#include "ipc.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

static int calculate(const char *text, int64_t *result)
{
    char *end;
    errno = 0;
    long count = strtol(text, &end, 10);
    if (errno || end == text || count < 1 || count > MAX_NUMBERS)
        return BAD_INPUT;

    __int128 sum = 0; /* Enough for 100 million signed 64-bit numbers. */
    for (long i = 0; i < count; ++i)
    {
        text = end;
        if (!isspace((unsigned char)*text))
            return BAD_INPUT;
        errno = 0;
        long long value = strtoll(text, &end, 10);
        if (errno || end == text)
            return BAD_INPUT;
        sum += value;
    }
    while (isspace((unsigned char)*end))
        ++end;
    if (*end)
        return BAD_INPUT;
    if (sum < INT64_MIN || sum > INT64_MAX)
        return OVERFLOW;
    *result = (int64_t)sum;
    return OK;
}

static void handle(Mailbox *box, Packet *packet, zmq_msg_t *message)
{
    if (packet->reply)
    {
        send_back(box, packet);
    }
    else if (packet->step + 1 < packet->depth)
    {
        ++packet->step;
        memcpy(zmq_msg_data(message), packet, sizeof(*packet));
        if (send_packet(box, packet->route[packet->step], message) < 0)
        {
            --packet->step;
            packet->status = UNAVAILABLE;
            send_back(box, packet);
        }
    }
    else
    {
        if (packet->command == EXEC)
        {
            const char *data = zmq_msg_data(message);
            size_t length = zmq_msg_size(message);
            packet->status = length > sizeof(*packet) && data[length - 1] == '\0'
                                 ? calculate(data + sizeof(*packet), &packet->sum)
                                 : BAD_INPUT;
        }
        send_back(box, packet);
    }
}

int main(int argc, char **argv)
{
    if (argc != 4)
        return EXIT_FAILURE;
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != atoi(argv[3]))
        return EXIT_FAILURE;

    int token = atoi(argv[2]);
    Mailbox box;
    if (open_mailbox(&box, argv[1], token) == 0)
    {
        zmq_pollitem_t item = {.socket = box.inbox, .events = ZMQ_POLLIN};
        while (zmq_poll(&item, 1, -1) >= 0 || zmq_errno() == EINTR)
        {
            zmq_msg_t message;
            Packet packet;
            if (receive_packet(&box, &message, &packet))
                handle(&box, &packet, &message);
            zmq_msg_close(&message);
        }
    }
    close_mailbox(&box, token);
    return EXIT_FAILURE;
}
