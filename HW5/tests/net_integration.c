#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define LINE_SIZE 8192
#define TIMEOUT_MS 5000
#define CLIENT_COUNT 3
#define MONITOR_COUNT 10
#define MONITOR_DISCONNECT_COUNT 5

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

    if (rc != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rc));
        return -1;
    }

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

static int send_all(int fd, const char *data, size_t length) {
    size_t sent = 0;

    while (sent < length) {
        ssize_t n = send(fd, data + sent,
                         length - sent, MSG_NOSIGNAL);

        if (n > 0) {
            sent += (size_t)n;
            continue;
        }

        if (n < 0 && errno == EINTR)
            continue;

        return -1;
    }

    return 0;
}

static int send_line(int fd, const char *line) {
    char buffer[LINE_SIZE];

    int n = snprintf(buffer, sizeof(buffer), "%s\n", line);

    if (n < 0 || (size_t)n >= sizeof(buffer))
        return -1;

    return send_all(fd, buffer, (size_t)n);
}

static int receive_line(int fd,
                        char *line,
                        size_t capacity,
                        int timeout_ms) {
    size_t used = 0;

    if (capacity < 2)
        return -1;

    for (;;) {
        struct pollfd descriptor = {
            .fd = fd,
            .events = POLLIN,
            .revents = 0
        };

        int rc = poll(&descriptor, 1, timeout_ms);

        if (rc == 0)
            return -2;

        if (rc < 0) {
            if (errno == EINTR)
                continue;

            return -1;
        }

        if (descriptor.revents & (POLLERR | POLLNVAL))
            return -1;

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

            if (used > 0 && line[used - 1] == '\r')
                line[used - 1] = '\0';

            return 1;
        }

        if (used + 1 >= capacity)
            return -1;

        line[used++] = ch;
    }
}

static int expect_prefix(int fd,
                         const char *prefix,
                         char *result,
                         size_t capacity) {
    char line[LINE_SIZE];

    for (int i = 0; i < 100000; i++) {
        int rc = receive_line(fd, line, sizeof(line), TIMEOUT_MS);

        if (rc != 1)
            return -1;

        if (strncmp(line, prefix, strlen(prefix)) == 0) {
            snprintf(result, capacity, "%s", line);
            return 0;
        }
    }

    return -1;
}

static int expect_disconnect_event(int fd, int expected_id) {
    char line[LINE_SIZE];

    for (int i = 0; i < 100000; i++) {
        int rc = receive_line(fd, line, sizeof(line), TIMEOUT_MS);

        if (rc != 1)
            return -1;

        int id;

        if (sscanf(line, "EVENT DISCONNECTED %d", &id) == 1 &&
            id == expected_id) {
            return 0;
        }
    }

    return -1;
}

static int connect_registered(const char *host,
                              const char *port,
                              const char *role,
                              int *client_id) {
    int fd = connect_to_server(host, port);

    if (fd < 0)
        return -1;

    char line[LINE_SIZE];

    if (receive_line(fd, line, sizeof(line), TIMEOUT_MS) != 1 ||
        sscanf(line, "CONNECTED %d", client_id) != 1) {
        close(fd);
        return -1;
    }

    if (strcmp(role, "CONTROL") == 0) {
        const char *token = getenv("FIRE_CONTROL_TOKEN");

        if (!token || !token[0]) {
            close(fd);
            return -1;
        }

        char registration[256];

        int n = snprintf(registration, sizeof(registration),
                         "CONTROL %s", token);

        if (n < 0 || (size_t)n >= sizeof(registration) ||
            send_line(fd, registration) != 0) {
            close(fd);
            return -1;
        }
    } else if (send_line(fd, role) != 0) {
        close(fd);
        return -1;
    }

    if (expect_prefix(fd, "ROLE ", line, sizeof(line)) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static int connect_plain_client(const char *host,
                               const char *port,
                               int *client_id) {
    int fd = connect_to_server(host, port);

    if (fd < 0)
        return -1;

    char line[LINE_SIZE];

    if (receive_line(fd, line, sizeof(line), TIMEOUT_MS) != 1 ||
        sscanf(line, "CONNECTED %d", client_id) != 1) {
        close(fd);
        return -1;
    }

    return fd;
}

static void test_reject_unauthorized_control(const char *host,
                                             const char *port) {
    int fd = connect_to_server(host, port);

    if (fd < 0)
        fail("Не удалось подключить тест неавторизованного клиента");

    char line[LINE_SIZE];
    int id;

    if (receive_line(fd, line, sizeof(line), TIMEOUT_MS) != 1 ||
        sscanf(line, "CONNECTED %d", &id) != 1) {
        close(fd);
        fail("Не получен ID неавторизованного клиента");
    }

    if (send_line(fd, "CONTROL definitely-wrong-token") != 0) {
        close(fd);
        fail("Не удалось отправить неправильный токен");
    }

    if (expect_prefix(fd, "ERROR AUTHENTICATION_FAILED",
                      line, sizeof(line)) != 0) {
        close(fd);
        fail("Сервер не отклонил неправильный токен");
    }

    close(fd);

    printf("[OK] Неверный управляющий токен отклонён\n");
}

static void test_list(int control_fd,
                      const int *client_ids,
                      int client_count,
                      const int *monitor_ids,
                      int monitor_count) {
    if (send_line(control_fd, "LIST") != 0)
        fail("Не удалось отправить LIST");

    int clients_found = 0;
    int monitors_found = 0;
    int controls_found = 0;

    char line[LINE_SIZE];

    for (int i = 0; i < 100000; i++) {
        if (receive_line(control_fd, line,
                         sizeof(line), TIMEOUT_MS) != 1) {
            fail("Не получен ответ на LIST");
        }

        int id;
        char role[64];

        if (sscanf(line, "CLIENT %d %63s", &id, role) == 2) {
            if (strcmp(role, "FIRE_CLIENT") == 0) {
                for (int j = 0; j < client_count; j++) {
                    if (client_ids[j] == id) {
                        clients_found++;
                        break;
                    }
                }
            }

            if (strcmp(role, "FIRE_MONITOR") == 0) {
                for (int j = 0; j < monitor_count; j++) {
                    if (monitor_ids[j] == id) {
                        monitors_found++;
                        break;
                    }
                }
            }

            if (strcmp(role, "FIRE_CONTROL") == 0)
                controls_found++;
        }

        if (strcmp(line, "LIST_END") == 0)
            break;
    }

    if (clients_found != client_count ||
        monitors_found != monitor_count ||
        controls_found != 1) {
        fail("LIST вернул неверный состав подключённых клиентов");
    }

    printf("[OK] LIST: обнаружены %d клиента и %d монитора\n",
           clients_found, monitors_found);
}

static void test_monitor_snapshot(int monitor_fd, int monitor_id) {
    char line[LINE_SIZE];

    if (expect_prefix(monitor_fd, "@FRAME ", line, sizeof(line)) != 0) {
        fprintf(stderr,
                "[FAIL] Монитор %d не получил начальный снимок мира\n",
                monitor_id);
        exit(EXIT_FAILURE);
    }

    printf("[OK] Монитор %d получил снимок мира\n", monitor_id);
}

static void test_disconnect(int control_fd,
                            int monitor_fd,
                            int monitor_id) {
    char command[64];
    char line[LINE_SIZE];

    snprintf(command, sizeof(command),
             "DISCONNECT %d", monitor_id);

    if (send_line(control_fd, command) != 0)
        fail("Не удалось отправить DISCONNECT");

    if (expect_prefix(control_fd, "OK DISCONNECT",
                      line, sizeof(line)) != 0) {
        fail("Сервер не подтвердил отключение");
    }

    if (expect_disconnect_event(control_fd, monitor_id) != 0)
        fail("Не получено уведомление об отключении нужного монитора");

    if (expect_prefix(monitor_fd, "SERVER_DISCONNECT",
                      line, sizeof(line)) != 0) {
        fail("Монитор не получил уведомление об отключении");
    }

    close(monitor_fd);

    printf("[OK] DISCONNECT: монитор %d отключён\n", monitor_id);
}

static void test_abrupt_disconnect(int control_fd,
                                   int client_fd,
                                   int client_id) {
    close(client_fd);

    if (expect_disconnect_event(control_fd, client_id) != 0)
        fail("Сервер не обнаружил аварийное отключение клиента");

    printf("[OK] Обнаружено аварийное отключение клиента %d\n",
           client_id);
}

static void test_ping(int control_fd) {
    char line[LINE_SIZE];

    if (send_line(control_fd, "PING") != 0)
        fail("Не удалось отправить PING");

    if (expect_prefix(control_fd, "PONG",
                      line, sizeof(line)) != 0) {
        fail("Сервер не ответил на PING");
    }

    printf("[OK] PING: сервер отвечает\n");
}

static void test_shutdown(int control_fd,
                          int *client_fds,
                          int client_count,
                          int *monitor_fds,
                          int monitor_count) {
    char line[LINE_SIZE];

    if (send_line(control_fd, "SHUTDOWN") != 0)
        fail("Не удалось отправить SHUTDOWN");

    if (expect_prefix(control_fd, "OK SHUTDOWN",
                      line, sizeof(line)) != 0) {
        fail("Сервер не подтвердил остановку");
    }

    if (expect_prefix(control_fd, "SERVER_SHUTDOWN",
                      line, sizeof(line)) != 0) {
        fail("Управляющий клиент не получил уведомление");
    }

    for (int i = 0; i < client_count; i++) {
        if (expect_prefix(client_fds[i], "SERVER_SHUTDOWN",
                          line, sizeof(line)) != 0) {
            fail("Обычный клиент не получил уведомление");
        }

        close(client_fds[i]);
    }

    for (int i = 0; i < monitor_count; i++) {
        if (expect_prefix(monitor_fds[i], "SERVER_SHUTDOWN",
                          line, sizeof(line)) != 0) {
            fail("Монитор не получил уведомление");
        }

        close(monitor_fds[i]);
    }

    close(control_fd);

    printf("[OK] SHUTDOWN: все оставшиеся клиенты получили уведомление\n");
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr,
                "Использование: %s IP_СЕРВЕРА ПОРТ\n",
                argv[0]);
        return 2;
    }

    if (!getenv("FIRE_CONTROL_TOKEN")) {
        fprintf(stderr, "Не задан FIRE_CONTROL_TOKEN\n");
        return 2;
    }

    const char *host = argv[1];
    const char *port = argv[2];

    int client_fds[CLIENT_COUNT];
    int client_ids[CLIENT_COUNT];

    int monitor_fds[MONITOR_COUNT];
    int monitor_ids[MONITOR_COUNT];
    int original_monitor_ids[MONITOR_COUNT];

    int control_id;

    printf("========================================\n");
    printf("       СЕТЕВОЕ СТРЕСС-ТЕСТИРОВАНИЕ\n");
    printf("========================================\n");

    int control_fd = connect_registered(
        host, port, "CONTROL", &control_id
    );

    if (control_fd < 0)
        fail("Не удалось подключить управляющего клиента");

    printf("[OK] Управляющий клиент: %d\n", control_id);

    test_reject_unauthorized_control(host, port);

    for (int i = 0; i < CLIENT_COUNT; i++) {
        client_fds[i] = connect_plain_client(
            host, port, &client_ids[i]
        );

        if (client_fds[i] < 0)
            fail("Не удалось подключить обычного клиента");
    }

    printf("[OK] Подключено обычных клиентов: %d\n",
           CLIENT_COUNT);

    for (int i = 0; i < MONITOR_COUNT; i++) {
        monitor_fds[i] = connect_registered(
            host, port, "MONITOR", &monitor_ids[i]
        );

        if (monitor_fds[i] < 0)
            fail("Не удалось подключить монитор");

        original_monitor_ids[i] = monitor_ids[i];
    }

    printf("[OK] Подключено независимых мониторов: %d\n",
           MONITOR_COUNT);

    for (int i = 0; i < MONITOR_COUNT; i++)
        test_monitor_snapshot(monitor_fds[i], monitor_ids[i]);

    test_list(
        control_fd,
        client_ids,
        CLIENT_COUNT,
        monitor_ids,
        MONITOR_COUNT
    );

    for (int i = 0; i < MONITOR_DISCONNECT_COUNT; i++) {
        test_disconnect(
            control_fd,
            monitor_fds[i],
            monitor_ids[i]
        );
        monitor_fds[i] = -1;
    }

    for (int i = 0; i < MONITOR_DISCONNECT_COUNT; i++) {
        int new_monitor_id;
        int new_monitor_fd = connect_registered(
            host, port, "MONITOR", &new_monitor_id
        );

        if (new_monitor_fd < 0)
            fail("Не удалось повторно подключить монитор");

        for (int j = 0; j < MONITOR_COUNT; j++) {
            if (new_monitor_id == original_monitor_ids[j])
                fail("Повторно подключённому монитору присвоен старый ID");
        }

        for (int j = 0; j < i; j++) {
            if (new_monitor_id == monitor_ids[j])
                fail("Два повторно подключённых монитора получили одинаковый ID");
        }

        monitor_fds[i] = new_monitor_fd;
        monitor_ids[i] = new_monitor_id;

        test_monitor_snapshot(monitor_fds[i], monitor_ids[i]);

        printf("[OK] Повторное подключение монитора: новый ID %d\n",
               new_monitor_id);
    }

    test_list(
        control_fd,
        client_ids,
        CLIENT_COUNT,
        monitor_ids,
        MONITOR_COUNT
    );

    test_abrupt_disconnect(
        control_fd,
        client_fds[0],
        client_ids[0]
    );

    for (int i = 1; i < CLIENT_COUNT; i++) {
        client_fds[i - 1] = client_fds[i];
        client_ids[i - 1] = client_ids[i];
    }

    int new_client_id;

    int new_client_fd = connect_plain_client(
        host, port, &new_client_id
    );

    if (new_client_fd < 0)
        fail("Не удалось повторно подключить обычного клиента");

    if (new_client_id == client_ids[0])
        fail("Повторно подключённому клиенту присвоен старый ID");

    client_fds[CLIENT_COUNT - 1] = new_client_fd;
    client_ids[CLIENT_COUNT - 1] = new_client_id;

    printf("[OK] Повторное подключение клиента: новый ID %d\n",
           new_client_id);

    test_list(
        control_fd,
        client_ids,
        CLIENT_COUNT,
        monitor_ids,
        MONITOR_COUNT
    );

    test_ping(control_fd);

    test_shutdown(
        control_fd,
        client_fds,
        CLIENT_COUNT,
        monitor_fds,
        MONITOR_COUNT
    );

    printf("\nВсе сетевые стресс-тесты пройдены.\n");

    return 0;
}