#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 64
#define BUFFER_SIZE 128
#define TIMEOUT_MS 3000
#define RECONNECT_COUNT 8

static void fail(const char *message) {
    fprintf(stderr, "[FAIL] %s\n", message);
    exit(EXIT_FAILURE);
}

static int connect_to_server(const char *host, const char *port) {
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    struct addrinfo *it;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int rc = getaddrinfo(host, port, &hints, &result);

    if (rc != 0)
        return -1;

    int fd = -1;

    for (it = result; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype,
                    it->ai_protocol);

        if (fd < 0)
            continue;

        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0)
            break;

        close(fd);
        fd = -1;
    }

    freeaddrinfo(result);
    return fd;
}

static int receive_line(int fd, char *line, size_t capacity) {
    size_t used = 0;

    while (used + 1 < capacity) {
        struct pollfd descriptor = {
            .fd = fd,
            .events = POLLIN,
            .revents = 0
        };

        int rc = poll(&descriptor, 1, TIMEOUT_MS);

        if (rc <= 0)
            return rc == 0 ? -2 : -1;

        char ch;
        ssize_t n = recv(fd, &ch, 1, 0);

        if (n == 0)
            return 0;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }

        if (ch == '\n') {
            line[used] = '\0';
            return 1;
        }

        line[used++] = ch;
    }

    return -1;
}

static int connect_registered(const char *host,
                              const char *port,
                              int *id) {
    int fd = connect_to_server(host, port);

    if (fd < 0)
        return -1;

    char line[BUFFER_SIZE];

    if (receive_line(fd, line, sizeof(line)) != 1 ||
        sscanf(line, "CONNECTED %d", id) != 1) {
        close(fd);
        return -1;
    }

    return fd;
}

static void pause_ms(long milliseconds) {
    struct timespec request = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * 1000000L
    };

    while (nanosleep(&request, &request) < 0 && errno == EINTR)
        ;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr,
                "Использование: %s IP_СЕРВЕРА ПОРТ\n",
                argv[0]);
        return 2;
    }

    int fds[MAX_CLIENTS];
    int ids[MAX_CLIENTS];

    printf("========================================\n");
    printf("       ТЕСТ ПРОПУСКНОЙ СПОСОБНОСТИ\n");
    printf("========================================\n");

    for (int i = 0; i < MAX_CLIENTS; i++) {
        fds[i] = connect_registered(argv[1], argv[2], &ids[i]);

        if (fds[i] < 0)
            fail("Сервер не смог принять 64 подключения");

        printf("[OK] Клиент %d подключён, ID %d\n",
               i + 1, ids[i]);
    }

    printf("[OK] Все 64 места заняты\n");

    int overflow_fd = connect_to_server(argv[1], argv[2]);

    if (overflow_fd >= 0) {
        char line[BUFFER_SIZE];
        int rc = receive_line(overflow_fd, line, sizeof(line));

        if (rc != 0) {
            close(overflow_fd);
            fail("Сервер принял лишнего клиента при заполненной таблице");
        }

        close(overflow_fd);
    }

    printf("[OK] 65-е подключение отклонено\n");

    for (int i = 0; i < RECONNECT_COUNT; i++) {
        close(fds[i]);
        fds[i] = -1;
    }

    pause_ms(250);

    printf("[OK] Освобождено %d соединений\n",
           RECONNECT_COUNT);

    for (int i = 0; i < RECONNECT_COUNT; i++) {
        int new_id;

        fds[i] = connect_registered(argv[1], argv[2], &new_id);

        if (fds[i] < 0)
            fail("Сервер не освободил слоты после отключения клиентов");

        if (new_id == ids[i])
            fail("Повторное подключение получило старый ID");

        ids[i] = new_id;
    }

    printf("[OK] Повторно заняты все освобождённые места\n");

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (fds[i] >= 0)
            close(fds[i]);
    }

    printf("\nТест максимального числа подключений пройден.\n");

    return 0;
}