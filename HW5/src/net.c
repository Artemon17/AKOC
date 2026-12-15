#define _POSIX_C_SOURCE 200809L

#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define NET_MAX_CLIENTS 64
#define NET_MAX_QUEUE (8U * 1024U * 1024U)
#define NET_MAX_SNAPSHOT (8U * 1024U * 1024U)
#define NET_QUEUE_TIMEOUT_MS 30000LL
#define NET_INPUT_SIZE 512
#define NET_TOKEN_SIZE 128

typedef enum {
    NET_ROLE_CLIENT = 0,
    NET_ROLE_MONITOR,
    NET_ROLE_CONTROL
} NetRole;

typedef struct {
    int fd;
    int id;
    NetRole role;
    int role_selected;
    int close_after_flush;

    char ip[INET_ADDRSTRLEN];
    unsigned short port;

    char input[NET_INPUT_SIZE];
    size_t input_used;

    char *out;
    size_t capacity;
    size_t used;
    size_t sent;
    long long queue_started_ms;
} NetClient;

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} TextBuffer;

static int listen_fd = -1;
static int next_client_id = 1;
static int shutdown_requested = 0;
static int control_auth_enabled = 0;

static char control_token[NET_TOKEN_SIZE];
static NetClient clients[NET_MAX_CLIENTS];

static void notify_controllers(const char *message);

static long long monotonic_milliseconds(void) {
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;

    return (long long)now.tv_sec * 1000LL +
           (long long)now.tv_nsec / 1000000LL;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0)
        return -1;

    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int configure_control_auth(void) {
    const char *token = getenv("FIRE_CONTROL_TOKEN");

    control_auth_enabled = 0;
    memset(control_token, 0, sizeof(control_token));

    if (!token || !token[0]) {
        fprintf(stderr,
                "[NET] Управление отключено: FIRE_CONTROL_TOKEN не задан\n");
        return 0;
    }

    size_t length = strlen(token);

    if (length < 8 || length >= sizeof(control_token) ||
        strpbrk(token, " \t\r\n") != NULL) {
        fprintf(stderr,
                "[NET] Ошибка: токен должен содержать от 8 до 127 символов без пробелов\n");
        return -1;
    }

    memcpy(control_token, token, length);
    control_auth_enabled = 1;

    printf("[NET] Аутентификация управляющего клиента включена\n");

    return 0;
}

static const char *role_name(NetRole role) {
    switch (role) {
        case NET_ROLE_CLIENT:
            return "FIRE_CLIENT";

        case NET_ROLE_MONITOR:
            return "FIRE_MONITOR";

        case NET_ROLE_CONTROL:
            return "FIRE_CONTROL";
    }

    return "UNKNOWN";
}

static void client_close(NetClient *client) {
    if (client->fd < 0)
        return;

    int id = client->id;
    NetRole role = client->role;

    char ip[INET_ADDRSTRLEN];
    unsigned short port = client->port;

    snprintf(ip, sizeof(ip), "%s", client->ip);

    close(client->fd);
    free(client->out);

    memset(client, 0, sizeof(*client));
    client->fd = -1;

    if (id > 0 && listen_fd >= 0) {
        printf("[NET] Клиент %d отключился: %s (%s:%u)\n",
               id, role_name(role), ip, (unsigned)port);

        fflush(stdout);

        char event[256];

        snprintf(event, sizeof(event),
                 "EVENT DISCONNECTED %d %s %s %u\n",
                 id, role_name(role), ip, (unsigned)port);

        notify_controllers(event);
    }
}

static int queue_text(NetClient *client,
                      const char *text,
                      size_t length) {
    if (client->fd < 0 || !text)
        return -1;

    if (client->sent > 0) {
        size_t remaining = client->used - client->sent;

        if (remaining > 0) {
            memmove(client->out,
                    client->out + client->sent,
                    remaining);
        }

        client->used = remaining;
        client->sent = 0;
    }

    if (client->used > NET_MAX_QUEUE ||
        length > NET_MAX_QUEUE - client->used) {
        return -1;
    }

    if (length > 0 && client->used == 0)
        client->queue_started_ms = monotonic_milliseconds();

    size_t needed = client->used + length;

    if (needed > client->capacity) {
        size_t new_capacity =
            client->capacity ? client->capacity : 4096;

        while (new_capacity < needed) {
            if (new_capacity > NET_MAX_QUEUE / 2) {
                new_capacity = NET_MAX_QUEUE;
                break;
            }

            new_capacity *= 2;
        }

        if (new_capacity < needed)
            return -1;

        char *new_out = realloc(client->out, new_capacity);

        if (!new_out)
            return -1;

        client->out = new_out;
        client->capacity = new_capacity;
    }

    if (length > 0) {
        memcpy(client->out + client->used, text, length);
        client->used += length;
    }

    return 0;
}

static int queue_format(NetClient *client,
                        const char *format,
                        ...) {
    char buffer[1024];

    va_list args;
    va_start(args, format);

    int length = vsnprintf(buffer, sizeof(buffer), format, args);

    va_end(args);

    if (length < 0 || (size_t)length >= sizeof(buffer))
        return -1;

    return queue_text(client, buffer, (size_t)length);
}

static void notify_controllers(const char *message) {
    if (!message || listen_fd < 0)
        return;

    size_t length = strlen(message);

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0 ||
            client->role != NET_ROLE_CONTROL) {
            continue;
        }

        if (queue_text(client, message, length) != 0) {
            fprintf(stderr,
                    "[NET] Не удалось отправить уведомление управляющему клиенту %d\n",
                    client->id);
        }
    }
}

static void flush_client(NetClient *client) {
    while (client->fd >= 0 && client->sent < client->used) {
        ssize_t n = send(
            client->fd,
            client->out + client->sent,
            client->used - client->sent,
            MSG_NOSIGNAL
        );

        if (n > 0) {
            client->sent += (size_t)n;
            continue;
        }

        if (n < 0 && errno == EINTR)
            continue;

        if (n < 0 &&
            (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }

        client_close(client);
        return;
    }

    if (client->fd >= 0) {
        client->used = 0;
        client->sent = 0;
        client->queue_started_ms = 0;

        if (client->close_after_flush) {
            shutdown(client->fd, SHUT_WR);
            client_close(client);
        }
    }
}

static void disconnect_stalled_clients(void) {
    long long now = monotonic_milliseconds();

    if (now == 0)
        return;

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0 || client->used <= client->sent ||
            client->queue_started_ms == 0) {
            continue;
        }

        if (now - client->queue_started_ms >= NET_QUEUE_TIMEOUT_MS) {
            fprintf(stderr,
                    "[NET] Клиент %d отключён: очередь отправки не освобождалась 30 секунд\\n",
                    client->id);
            client_close(client);
        }
    }
}

static int find_client_by_id(int id) {
    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0 && clients[i].id == id)
            return i;
    }

    return -1;
}

static void handle_list_command(NetClient *controller) {
    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0)
            continue;

        if (queue_format(
                controller,
                "CLIENT %d %s %s %u\n",
                client->id,
                role_name(client->role),
                client->ip,
                (unsigned)client->port) != 0) {
            return;
        }
    }

    queue_text(controller, "LIST_END\n", 9);
}

static void handle_disconnect_command(NetClient *controller,
                                      const char *line) {
    int id;
    char extra;

    if (sscanf(line, "DISCONNECT %d %c", &id, &extra) != 1 ||
        id <= 0) {
        queue_text(controller, "ERROR INVALID_ID\n",
                   sizeof("ERROR INVALID_ID\n") - 1);
        return;
    }

    int index = find_client_by_id(id);

    if (index < 0) {
        queue_text(controller, "ERROR CLIENT_NOT_FOUND\n",
                   sizeof("ERROR CLIENT_NOT_FOUND\n") - 1);
        return;
    }

    NetClient *target = &clients[index];

    if (target == controller ||
        target->role == NET_ROLE_CONTROL) {
        queue_text(controller, "ERROR OPERATION_NOT_ALLOWED\n",
                   sizeof("ERROR OPERATION_NOT_ALLOWED\n") - 1);
        return;
    }

    static const char message[] = "SERVER_DISCONNECT\n";

    if (queue_text(target, message, sizeof(message) - 1) != 0) {
        client_close(target);
        queue_text(controller, "ERROR DISCONNECT_FAILED\n",
                   sizeof("ERROR DISCONNECT_FAILED\n") - 1);
        return;
    }

    target->close_after_flush = 1;

    queue_format(controller, "OK DISCONNECT %d\n", id);
}

static void handle_control_command(NetClient *controller,
                                   const char *line) {
    if (strcmp(line, "LIST") == 0) {
        handle_list_command(controller);
        return;
    }

    if (strncmp(line, "DISCONNECT ", 11) == 0) {
        handle_disconnect_command(controller, line);
        return;
    }

    if (strcmp(line, "SHUTDOWN") == 0) {
        shutdown_requested = 1;

        queue_text(controller, "OK SHUTDOWN\n",
                   sizeof("OK SHUTDOWN\n") - 1);
        return;
    }

    if (strcmp(line, "PING") == 0) {
        queue_text(controller, "PONG\n", sizeof("PONG\n") - 1);
        return;
    }

    queue_text(controller, "ERROR UNKNOWN_COMMAND\n",
               sizeof("ERROR UNKNOWN_COMMAND\n") - 1);
}

static void reject_control_client(NetClient *client,
                                   const char *message) {
    queue_text(client, message, strlen(message));

    client->role = NET_ROLE_CLIENT;
    client->role_selected = 1;
    client->close_after_flush = 1;
}

static void handle_client_line(NetClient *client,
                               char *line) {
    if (!client->role_selected) {
        if (strcmp(line, "MONITOR") == 0 ||
            strcmp(line, "HELLO MONITOR") == 0) {
            client->role = NET_ROLE_MONITOR;
        } else if (strncmp(line, "CONTROL ", 8) == 0) {
            const char *provided_token = line + 8;

            if (!control_auth_enabled) {
                reject_control_client(
                    client,
                    "ERROR CONTROL_DISABLED\n"
                );
                return;
            }

            if (strcmp(provided_token, control_token) != 0) {
                reject_control_client(
                    client,
                    "ERROR AUTHENTICATION_FAILED\n"
                );
                return;
            }

            client->role = NET_ROLE_CONTROL;
        } else if (strcmp(line, "CONTROL") == 0 ||
                   strcmp(line, "HELLO CONTROL") == 0) {
            reject_control_client(
                client,
                "ERROR TOKEN_REQUIRED\n"
            );
            return;
        } else {
            client->role = NET_ROLE_CLIENT;
        }

        client->role_selected = 1;

        queue_format(
            client,
            "ROLE %d %s\n",
            client->id,
            role_name(client->role)
        );

        char event[256];

        snprintf(event, sizeof(event),
                 "EVENT ROLE %d %s %s %u\n",
                 client->id,
                 role_name(client->role),
                 client->ip,
                 (unsigned)client->port);

        notify_controllers(event);
        return;
    }

    if (client->role == NET_ROLE_CONTROL)
        handle_control_command(client, line);
}

static void read_client_data(NetClient *client) {
    char buffer[1024];

    for (;;) {
        ssize_t n = recv(client->fd, buffer, sizeof(buffer), 0);

        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                char ch = buffer[i];

                if (ch == '\n') {
                    client->input[client->input_used] = '\0';

                    if (client->input_used > 0 &&
                        client->input[client->input_used - 1] == '\r') {
                        client->input[client->input_used - 1] = '\0';
                    }

                    handle_client_line(client, client->input);
                    client->input_used = 0;

                    if (client->fd < 0)
                        return;

                    continue;
                }

                if (client->input_used + 1 >= sizeof(client->input)) {
                    client_close(client);
                    return;
                }

                client->input[client->input_used++] = ch;
            }

            if (client->fd < 0)
                return;

            continue;
        }

        if (n == 0) {
            client_close(client);
            return;
        }

        if (errno == EINTR)
            continue;

        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;

        client_close(client);
        return;
    }
}

static void accept_clients(void) {
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_length = sizeof(peer);

        int fd = accept(
            listen_fd,
            (struct sockaddr *)&peer,
            &peer_length
        );

        if (fd < 0) {
            if (errno == EINTR)
                continue;

            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;

            break;
        }

        if (set_nonblocking(fd) < 0) {
            close(fd);
            continue;
        }

        int slot = -1;

        for (int i = 0; i < NET_MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) {
                slot = i;
                break;
            }
        }

        if (slot < 0) {
            close(fd);
            continue;
        }

        NetClient *client = &clients[slot];

        memset(client, 0, sizeof(*client));

        client->fd = fd;
        client->id = next_client_id;
        client->role = NET_ROLE_CLIENT;

        if (next_client_id == INT_MAX)
            next_client_id = 1;
        else
            next_client_id++;

        inet_ntop(
            AF_INET,
            &peer.sin_addr,
            client->ip,
            sizeof(client->ip)
        );

        client->port = ntohs(peer.sin_port);

        if (queue_format(client, "CONNECTED %d\n", client->id) != 0) {
            client_close(client);
            continue;
        }

        char event[256];

        snprintf(event, sizeof(event),
                 "EVENT CONNECTED %d %s %u\n",
                 client->id,
                 client->ip,
                 (unsigned)client->port);

        notify_controllers(event);

        printf(
            "[NET] Клиент %d подключился: %s:%u\n",
            client->id,
            client->ip,
            (unsigned)client->port
        );

        fflush(stdout);
    }
}

static int text_buffer_reserve(TextBuffer *buffer,
                               size_t extra) {
    if (buffer->failed)
        return -1;

    if (buffer->length > NET_MAX_SNAPSHOT ||
        extra > NET_MAX_SNAPSHOT - buffer->length) {
        buffer->failed = 1;
        return -1;
    }

    size_t needed = buffer->length + extra + 1;

    if (needed <= buffer->capacity)
        return 0;

    size_t new_capacity =
        buffer->capacity ? buffer->capacity : 4096;

    while (new_capacity < needed) {
        if (new_capacity > NET_MAX_SNAPSHOT / 2) {
            new_capacity = NET_MAX_SNAPSHOT + 1;
            break;
        }

        new_capacity *= 2;
    }

    if (new_capacity < needed) {
        buffer->failed = 1;
        return -1;
    }

    char *new_data = realloc(buffer->data, new_capacity);

    if (!new_data) {
        buffer->failed = 1;
        return -1;
    }

    buffer->data = new_data;
    buffer->capacity = new_capacity;

    return 0;
}

static int text_buffer_append(TextBuffer *buffer,
                              const char *data,
                              size_t length) {
    if (text_buffer_reserve(buffer, length) != 0)
        return -1;

    memcpy(buffer->data + buffer->length, data, length);

    buffer->length += length;
    buffer->data[buffer->length] = '\0';

    return 0;
}

static int text_buffer_appendf(TextBuffer *buffer,
                               const char *format,
                               ...) {
    if (buffer->failed)
        return -1;

    va_list args;
    va_list copy;

    va_start(args, format);
    va_copy(copy, args);

    int needed = vsnprintf(NULL, 0, format, copy);

    va_end(copy);

    if (needed < 0) {
        va_end(args);
        buffer->failed = 1;
        return -1;
    }

    if (text_buffer_reserve(buffer, (size_t)needed) != 0) {
        va_end(args);
        return -1;
    }

    vsnprintf(
        buffer->data + buffer->length,
        buffer->capacity - buffer->length,
        format,
        args
    );

    va_end(args);

    buffer->length += (size_t)needed;

    return 0;
}

static char terrain_glyph(Terrain terrain) {
    switch (terrain) {
        case TERRAIN_GRASS:
            return '.';

        case TERRAIN_TREE:
            return 't';

        case TERRAIN_WATER:
            return 'w';

        case TERRAIN_FIREBREAK:
            return '_';
    }

    return '?';
}

static char team_glyph(int id) {
    if (id >= 0 && id <= 9)
        return (char)('0' + id);

    if (id >= 10 && id < 36)
        return (char)('A' + id - 10);

    return 'T';
}

static char cell_glyph(const World *w, int r, int c) {
    size_t index =
        (size_t)r * (size_t)w->map->cols + (size_t)c;

    if (w->occupant) {
        switch (w->occupant[index]) {
            case OCC_STATION:
                return 'S';

            case OCC_SENSOR:
                return 's';

            case OCC_TEAM:
                if (w->team_id)
                    return team_glyph(w->team_id[index]);

                return 'T';

            case OCC_NONE:
                break;
        }
    }

    switch (w->state[index]) {
        case ST_BURNING:
            return 'F';

        case ST_EXTINGUISHED:
            return 'x';

        case ST_BURNT:
            return '#';

        case ST_SAFE:
            break;
    }

    return terrain_glyph(w->map->cells[index]);
}

static void collect_stats(const World *w,
                          int stats[15]) {
    memset(stats, 0, 15 * sizeof(stats[0]));

    size_t cells =
        (size_t)w->map->rows * (size_t)w->map->cols;

    for (size_t i = 0; i < cells; i++) {
        switch (w->state[i]) {
            case ST_BURNING:
                stats[0]++;
                break;

            case ST_SAFE:
                stats[1]++;
                break;

            case ST_EXTINGUISHED:
                stats[2]++;
                break;

            case ST_BURNT:
                stats[3]++;
                break;
        }
    }

    for (int i = 0; i < w->teams_count; i++) {
        switch (w->teams[i].state) {
            case TEAM_IDLE:
                stats[4]++;
                break;

            case TEAM_MOVING:
                stats[5]++;
                break;

            case TEAM_EXTINGUISHING:
                stats[6]++;
                break;

            case TEAM_RETURNING:
                stats[7]++;
                break;
        }
    }

    for (int i = 0; i < w->tasks.count; i++) {
        switch (w->tasks.items[i].state) {
            case TASK_PENDING:
                stats[8]++;
                break;

            case TASK_ASSIGNED:
                stats[9]++;
                break;

            case TASK_IN_PROGRESS:
                stats[10]++;
                break;

            case TASK_DONE:
                stats[11]++;
                break;

            case TASK_CANCELLED:
                stats[12]++;
                break;
        }
    }

    stats[13] = w->in_flight.count;
    stats[14] = w->inbox.count;
}

static int build_snapshot(const World *w,
                          TextBuffer *buffer) {
    if (!w || !w->map || !w->map->cells ||
        !w->state || !w->occupant) {
        return -1;
    }

    int stats[15];
    collect_stats(w, stats);

    if (text_buffer_appendf(
            buffer,
            "@FRAME %d %d %d %d %d\n",
            w->tick,
            w->map->rows,
            w->map->cols,
            w->teams_count,
            w->tasks.count) != 0) {
        return -1;
    }

    if (text_buffer_appendf(
            buffer,
            "@STATS %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
            stats[0], stats[1], stats[2], stats[3],
            stats[4], stats[5], stats[6], stats[7],
            stats[8], stats[9], stats[10], stats[11],
            stats[12], stats[13], stats[14]) != 0) {
        return -1;
    }

    if (text_buffer_appendf(
            buffer,
            "@INFO %d %d %d %d\n",
            w->sensors_count,
            w->in_flight.count + w->inbox.count,
            w->seen_count,
            w->next_message_id) != 0) {
        return -1;
    }

    for (int r = 0; r < w->map->rows; r++) {
        if (text_buffer_appendf(buffer, "@MAP %d ", r) != 0)
            return -1;

        for (int c = 0; c < w->map->cols; c++) {
            char glyph = cell_glyph(w, r, c);

            if (text_buffer_append(buffer, &glyph, 1) != 0)
                return -1;
        }

        if (text_buffer_append(buffer, "\n", 1) != 0)
            return -1;
    }

    for (int i = 0; i < w->teams_count; i++) {
        const FireTeam *team = &w->teams[i];

        if (text_buffer_appendf(
                buffer,
                "@TEAM %d %d %d %d %d %d %d %.3f\n",
                team->id,
                team->r,
                team->c,
                (int)team->state,
                team->target_r,
                team->target_c,
                team->target_task_id,
                team->progress) != 0) {
            return -1;
        }
    }

    for (int i = 0; i < w->tasks.count; i++) {
        const Task *task = &w->tasks.items[i];

        if (text_buffer_appendf(
                buffer,
                "@TASK %d %d %d %d %d %d %d\n",
                task->id,
                task->r,
                task->c,
                (int)task->state,
                task->assigned_team_id,
                task->created_tick,
                task->completed_tick) != 0) {
            return -1;
        }
    }

    return text_buffer_append(buffer, "@END\n", 5);
}

int net_server_start(const char *ip, int port) {
    if (listen_fd >= 0)
        return -1;

    if (!ip || port < 1 || port > 65535)
        return -1;

    if (configure_control_auth() != 0)
        return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;

    int yes = 1;

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);

    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, NET_MAX_CLIENTS) < 0 ||
        set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }

    listen_fd = fd;
    shutdown_requested = 0;
    next_client_id = 1;

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        memset(&clients[i], 0, sizeof(clients[i]));
        clients[i].fd = -1;
    }

    return 0;
}

void net_server_wait(int timeout_ms) {
    if (listen_fd < 0)
        return;

    disconnect_stalled_clients();

    struct pollfd descriptors[NET_MAX_CLIENTS + 1];
    int client_slots[NET_MAX_CLIENTS + 1];

    nfds_t count = 1;

    descriptors[0].fd = listen_fd;
    descriptors[0].events = POLLIN;
    descriptors[0].revents = 0;

    client_slots[0] = -1;

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0)
            continue;

        descriptors[count].fd = client->fd;
        descriptors[count].events = POLLIN;

        if (client->sent < client->used)
            descriptors[count].events |= POLLOUT;

        descriptors[count].revents = 0;
        client_slots[count] = i;

        count++;
    }

    int rc = poll(descriptors, count, timeout_ms);

    if (rc < 0) {
        if (errno != EINTR)
            perror("poll");

        return;
    }

    if (rc == 0)
        return;

    if (descriptors[0].revents & POLLIN)
        accept_clients();

    for (nfds_t i = 1; i < count; i++) {
        int slot = client_slots[i];

        if (slot < 0 || clients[slot].fd < 0)
            continue;

        short events = descriptors[i].revents;

        if (events & (POLLERR | POLLNVAL)) {
            client_close(&clients[slot]);
            continue;
        }

        if (events & (POLLIN | POLLHUP))
            read_client_data(&clients[slot]);

        if (clients[slot].fd >= 0 && (events & POLLOUT))
            flush_client(&clients[slot]);
    }

    disconnect_stalled_clients();
}

void net_server_poll(void) {
    net_server_wait(0);
}

int net_shutdown_requested(void) {
    return shutdown_requested;
}

void net_publish(int tick, const char *message) {
    if (listen_fd < 0 || !message)
        return;

    char line[2048];

    int n = snprintf(
        line,
        sizeof(line),
        "[ТАКТ %d] %s\n",
        tick,
        message
    );

    if (n < 0)
        return;

    size_t length = (size_t)n;

    if (length >= sizeof(line))
        length = sizeof(line) - 1;

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0 ||
            client->role == NET_ROLE_CONTROL) {
            continue;
        }

        if (queue_text(client, line, length) != 0)
            client_close(client);
    }
}

void net_publish_state(const World *w) {
    if (listen_fd < 0 || !w)
        return;

    int has_monitor = 0;

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0 &&
            clients[i].role == NET_ROLE_MONITOR) {
            has_monitor = 1;
            break;
        }
    }

    if (!has_monitor)
        return;

    TextBuffer snapshot = {0};

    if (build_snapshot(w, &snapshot) != 0) {
        free(snapshot.data);
        return;
    }

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0 ||
            client->role != NET_ROLE_MONITOR) {
            continue;
        }

        if (queue_text(client, snapshot.data, snapshot.length) != 0)
            client_close(client);
    }

    free(snapshot.data);
}

void net_server_stop(void) {
    if (listen_fd < 0)
        return;

    close(listen_fd);
    listen_fd = -1;

    static const char stop_message[] =
        "SERVER_SHUTDOWN Сервер симуляции завершает работу\n";

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        NetClient *client = &clients[i];

        if (client->fd < 0)
            continue;

        if (queue_text(
                client,
                stop_message,
                sizeof(stop_message) - 1) != 0) {
            client_close(client);
            continue;
        }

        client->close_after_flush = 1;
        flush_client(client);
    }

    for (int attempt = 0; attempt < 20; attempt++) {
        struct pollfd descriptors[NET_MAX_CLIENTS];
        int slots[NET_MAX_CLIENTS];
        nfds_t count = 0;

        for (int i = 0; i < NET_MAX_CLIENTS; i++) {
            NetClient *client = &clients[i];

            if (client->fd < 0)
                continue;

            if (client->sent >= client->used) {
                flush_client(client);
                continue;
            }

            descriptors[count].fd = client->fd;
            descriptors[count].events = POLLOUT;
            descriptors[count].revents = 0;
            slots[count] = i;

            count++;
        }

        if (count == 0)
            break;

        int rc = poll(descriptors, count, 50);

        if (rc < 0 && errno != EINTR)
            break;

        for (nfds_t i = 0; i < count; i++) {
            int slot = slots[i];

            if (clients[slot].fd < 0)
                continue;

            if (descriptors[i].revents & POLLOUT)
                flush_client(&clients[slot]);

            if (descriptors[i].revents &
                (POLLERR | POLLHUP | POLLNVAL)) {
                client_close(&clients[slot]);
            }
        }
    }

    for (int i = 0; i < NET_MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0)
            client_close(&clients[i]);
    }

    memset(control_token, 0, sizeof(control_token));
    control_auth_enabled = 0;
}