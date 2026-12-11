#include "ipc.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOBS 64
#define SEPARATORS " \t\r\n"

typedef struct Node
{
    int id, token;
    pid_t pid;
    struct Node *parent;
} Node;

typedef struct
{
    Packet packet;
    int64_t deadline;
} Job;

static Node nodes[MAX_NODES];
static Job jobs[MAX_JOBS];
static Mailbox box;
static int next_token, next_request, ping_request, ping_answer;
static volatile sig_atomic_t stopped;
extern char **environ;

static void stop(int signal_number)
{
    (void)signal_number;
    stopped = 1;
}

static int64_t now_ms(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static Node *find_node(int id)
{
    for (int i = 0; i < MAX_NODES; ++i)
        if (nodes[i].token && nodes[i].id == id)
            return &nodes[i];
    return NULL;
}

static int alive(Node *node)
{
    if (node->pid && waitpid(node->pid, NULL, WNOHANG) == node->pid)
        node->pid = 0;
    return node->pid != 0;
}

static int live_route(const Packet *packet)
{
    for (int hop = 0; hop < packet->depth; ++hop)
    {
        int i = 0;
        while (i < MAX_NODES && nodes[i].token != packet->route[hop])
            ++i;
        if (i == MAX_NODES || !alive(&nodes[i]))
            return 0;
    }
    return 1;
}

static void report(Packet packet)
{
    if (packet.status == OK)
        printf("Ok:%d: %" PRId64 "\n", packet.id, packet.sum);
    else if (packet.status == BAD_INPUT)
        printf("Error:%d: Expected n integers (1 <= n <= %d)\n", packet.id, MAX_NUMBERS);
    else if (packet.status == OVERFLOW)
        printf("Error:%d: Sum overflow\n", packet.id);
    else
        printf("Error:%d: Node is unavailable\n", packet.id);
}

static int send_request(Node *node, int command, const char *args, Packet *packet)
{
    *packet = (Packet){.request = ++next_request, .command = command, .id = node->id};
    for (Node *hop = node; hop; hop = hop->parent)
        ++packet->depth;
    for (int i = packet->depth - 1; i >= 0; --i, node = node->parent)
        packet->route[i] = node->token;
    if (!live_route(packet))
        return 0;

    size_t size = args ? strlen(args) + 1 : 0;
    zmq_msg_t message;
    if (zmq_msg_init_size(&message, sizeof(*packet) + size) < 0)
        return 0;
    char *data = zmq_msg_data(&message);
    memcpy(data, packet, sizeof(*packet));
    if (args)
        memcpy(data + sizeof(*packet), args, size);
    int sent = send_packet(&box, packet->route[0], &message) == 0;
    zmq_msg_close(&message);
    return sent;
}

static int service(void)
{
    for (int batch = 0; batch < MAX_JOBS; ++batch)
    {
        Packet reply;
        zmq_msg_t message;
        int received = receive_packet(&box, &message, &reply);
        zmq_msg_close(&message);
        if (!received)
            break;
        if (!reply.reply)
            continue;
        if (reply.command == PING && reply.request == ping_request)
        {
            ping_answer = reply.status == OK;
        }
        else if (reply.command == EXEC)
        {
            for (int i = 0; i < MAX_JOBS; ++i)
            {
                if (jobs[i].packet.request == reply.request)
                {
                    report(reply);
                    jobs[i].packet.request = 0;
                    break;
                }
            }
        }
    }

    int pending = 0;
    for (int i = 0; i < MAX_JOBS; ++i)
    {
        Job *job = &jobs[i];
        if (!job->packet.request)
            continue;
        if (now_ms() >= job->deadline || !live_route(&job->packet))
        {
            job->packet.status = UNAVAILABLE;
            report(job->packet);
            job->packet.request = 0;
        }
        else
        {
            ++pending;
        }
    }
    return pending;
}

static int ping(Node *node)
{
    Packet request;
    if (!send_request(node, PING, NULL, &request))
        return 0;
    ping_request = request.request;
    ping_answer = -1;
    int64_t deadline = now_ms() + 1500;
    zmq_pollitem_t item = {.socket = box.inbox, .events = ZMQ_POLLIN};
    while (!stopped && ping_answer < 0 && now_ms() < deadline && live_route(&request))
    {
        zmq_poll(&item, 1, 25);
        service();
    }
    return ping_answer == 1;
}

static void terminate(Node *node)
{
    if (alive(node))
    {
        kill(node->pid, SIGTERM);
        kill(node->pid, SIGCONT);
        while (waitpid(node->pid, NULL, 0) < 0 && errno == EINTR)
            ;
        node->pid = 0;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/%d", box.directory, node->token);
    unlink(path);
}

static void create(int id, int parent_id)
{
    if (find_node(id))
    {
        puts("Error: Already exists");
        return;
    }
    Node *parent = parent_id == -1 ? NULL : find_node(parent_id);
    if (parent_id != -1 && !parent)
    {
        puts("Error: Parent not found");
        return;
    }
    if (parent && !ping(parent))
    {
        puts("Error: Parent is unavailable");
        return;
    }

    int i = 0;
    while (i < MAX_NODES && nodes[i].token)
        ++i;
    if (i == MAX_NODES)
    {
        puts("Error: Node limit reached");
        return;
    }

    Node *node = &nodes[i];
    *node = (Node){.id = id, .token = ++next_token, .parent = parent};
    char token[16], pid[32], worker[] = "./worker";
    snprintf(token, sizeof(token), "%d", node->token);
    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    char *args[] = {worker, (char *)box.directory, token, pid, NULL};

    int error = posix_spawn(&node->pid, worker, NULL, NULL, args, environ);
    if (error)
    {
        printf("Error: Cannot start worker: %s\n", strerror(error));
        *node = (Node){0};
    }
    else if (ping(node))
    {
        printf("Ok: %ld\n", (long)node->pid);
    }
    else
    {
        puts("Error: Worker did not start");
        terminate(node);
        *node = (Node){0};
    }
}

static void remove_node(Node *node)
{
    if (!ping(node))
    {
        puts("Error: Node is unavailable");
        return;
    }
    terminate(node);
    for (int i = 0; i < MAX_NODES; ++i)
        if (nodes[i].parent == node)
            nodes[i].parent = node->parent;
    *node = (Node){0};
    puts("Ok");
}

static void execute(Node *node, const char *args)
{
    for (int i = 0; i < MAX_JOBS; ++i)
    {
        if (jobs[i].packet.request)
            continue;
        if (send_request(node, EXEC, args, &jobs[i].packet))
        {
            jobs[i].deadline = now_ms() + 120000;
        }
        else
        {
            printf("Error:%d: Node is unavailable\n", node->id);
            jobs[i].packet.request = 0;
        }
        return;
    }
    printf("Error:%d: Too many pending requests\n", node->id);
}

static int get_id(char **rest, int *id)
{
    char *word = strtok_r(NULL, SEPARATORS, rest);
    if (!word)
        return 0;
    char *end;
    errno = 0;
    long value = strtol(word, &end, 10);
    if (errno || *end || value < INT_MIN || value > INT_MAX)
        return 0;
    *id = (int)value;
    return 1;
}

static int command(char *line)
{
    char *rest;
    char *name = strtok_r(line, SEPARATORS, &rest);
    if (!name)
        return 1;
    if (strcmp(name, "quit") == 0)
        return 0;

    int id, parent;
    if (!get_id(&rest, &id))
    {
        puts("Error: Expected node id");
    }
    else if (strcmp(name, "create") == 0)
    {
        if (id == -1 || !get_id(&rest, &parent) || strtok_r(NULL, SEPARATORS, &rest))
            puts("Error: Usage: create id parent (id cannot be -1)");
        else
            create(id, parent);
    }
    else
    {
        Node *node = find_node(id);
        if (strcmp(name, "exec") == 0)
        {
            if (node)
                execute(node, rest);
            else
                printf("Error:%d: Not found\n", id);
        }
        else if (strcmp(name, "ping") != 0 && strcmp(name, "remove") != 0)
        {
            puts("Error: Unknown command");
        }
        else if (strtok_r(NULL, SEPARATORS, &rest))
        {
            puts("Error: Unexpected argument");
        }
        else if (!node)
        {
            puts("Error: Not found");
        }
        else if (strcmp(name, "ping") == 0)
        {
            printf("Ok: %d\n", ping(node));
        }
        else
        {
            remove_node(node);
        }
    }
    return 1;
}

int main(void)
{
    char directory[] = "/tmp/oslab-XXXXXX";
    if (!mkdtemp(directory))
    {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    int ready = open_mailbox(&box, directory, 0) == 0;
    if (!ready)
        fprintf(stderr, "ZeroMQ: %s\n", zmq_strerror(zmq_errno()));
    zmq_pollitem_t items[] = {
        {.socket = box.inbox, .events = ZMQ_POLLIN},
        {.fd = STDIN_FILENO, .events = ZMQ_POLLIN}};
    char *line = NULL;
    size_t capacity = 0;
    int input = 1;
    while (ready && !stopped)
    {
        int pending = service();
        if (!input && !pending)
            break;
        if (zmq_poll(items, input ? 2 : 1, 50) < 0)
        {
            if (zmq_errno() == EINTR)
                continue;
            break;
        }
        if (input && items[1].revents)
            input = getline(&line, &capacity, stdin) >= 0 && command(line);
    }
    free(line);
    for (int i = 0; i < MAX_NODES; ++i)
        if (nodes[i].token)
            terminate(&nodes[i]);
    close_mailbox(&box, 0);
    rmdir(directory);
    return ready ? EXIT_SUCCESS : EXIT_FAILURE;
}
