#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define INPUT_SIZE 256
#define BUFFER_SIZE 2048
#define TOKEN_SIZE 128

static int connect_to_server(const char *host, const char *port) {
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    struct addrinfo *it;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int rc = getaddrinfo(host, port, &hints, &result);

    if (rc != 0) {
        fprintf(stderr, "Ошибка определения адреса: %s\n",
                gai_strerror(rc));
        return -1;
    }

    int fd = -1;

    for (it = result; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);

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
        ssize_t n = send(fd, data + sent, length - sent, MSG_NOSIGNAL);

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

static void print_help(void) {
    printf("\nДоступные команды:\n");
    printf("  LIST             показать подключённых клиентов\n");
    printf("  DISCONNECT ID    отключить клиента с указанным ID\n");
    printf("  PING             проверить соединение с сервером\n");
    printf("  SHUTDOWN         остановить сервер и симуляцию\n");
    printf("  HELP             показать справку\n");
    printf("  QUIT             отключить управляющую программу\n\n");
}

static int process_command(int fd, const char *line) {
    if (strcmp(line, "LIST") == 0 ||
        strcmp(line, "PING") == 0 ||
        strcmp(line, "SHUTDOWN") == 0) {
        char command[INPUT_SIZE];

        int n = snprintf(command, sizeof(command), "%s\n", line);

        if (n < 0 || (size_t)n >= sizeof(command))
            return 0;

        if (send_all(fd, command, (size_t)n) != 0) {
            perror("send");
            return -1;
        }

        return 0;
    }

    if (strncmp(line, "DISCONNECT ", 11) == 0) {
        char *end = NULL;
        errno = 0;

        long id = strtol(line + 11, &end, 10);

        if (errno != 0 || end == line + 11 ||
            *end != '\0' || id <= 0) {
            printf("Неверный ID клиента.\n");
            return 0;
        }

        char command[INPUT_SIZE];

        int n = snprintf(command, sizeof(command),
                         "DISCONNECT %ld\n", id);

        if (n < 0 || (size_t)n >= sizeof(command))
            return 0;

        if (send_all(fd, command, (size_t)n) != 0) {
            perror("send");
            return -1;
        }

        return 0;
    }

    if (strcmp(line, "HELP") == 0) {
        print_help();
        return 0;
    }

    if (strcmp(line, "QUIT") == 0 ||
        strcmp(line, "EXIT") == 0) {
        return 1;
    }

    if (line[0] != '\0')
        printf("Неизвестная команда. Используйте HELP.\n");

    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr,
                "Использование: %s IP_СЕРВЕРА ПОРТ\n",
                argv[0]);
        return 2;
    }

    const char *token = getenv("FIRE_CONTROL_TOKEN");

    if (!token || strlen(token) < 8 ||
        strlen(token) >= TOKEN_SIZE ||
        strpbrk(token, " \t\r\n") != NULL) {
        fprintf(stderr,
                "Не задан корректный FIRE_CONTROL_TOKEN.\n"
                "Токен должен содержать от 8 до 127 символов без пробелов.\n");
        return 2;
    }

    int fd = connect_to_server(argv[1], argv[2]);

    if (fd < 0) {
        fprintf(stderr,
                "Не удалось подключиться к %s:%s: %s\n",
                argv[1],
                argv[2],
                strerror(errno));
        return 1;
    }

    char registration[TOKEN_SIZE + 16];

    int registration_length = snprintf(
        registration,
        sizeof(registration),
        "CONTROL %s\n",
        token
    );

    if (registration_length < 0 ||
        (size_t)registration_length >= sizeof(registration) ||
        send_all(fd, registration, (size_t)registration_length) != 0) {
        fprintf(stderr, "Не удалось отправить запрос аутентификации.\n");
        close(fd);
        return 1;
    }

    printf("========================================\n");
    printf("       УПРАВЛЕНИЕ СИМУЛЯЦИЕЙ ЛЕСА\n");
    printf("========================================\n");
    printf("Сервер: %s:%s\n", argv[1], argv[2]);
    printf("Роль: FIRE_CONTROL\n");
    printf("Аутентификация: токен передан\n");

    print_help();

    char input[INPUT_SIZE];
    char buffer[BUFFER_SIZE];

    size_t input_used = 0;
    int dropping = 0;
    int running = 1;
    int prompt_needed = 1;

    struct pollfd descriptors[2];

    descriptors[0].fd = fd;
    descriptors[0].events = POLLIN;

    descriptors[1].fd = STDIN_FILENO;
    descriptors[1].events = POLLIN;

    while (running) {
        if (prompt_needed) {
            printf("> ");
            fflush(stdout);
            prompt_needed = 0;
        }

        int rc = poll(descriptors, 2, -1);

        if (rc < 0) {
            if (errno == EINTR)
                continue;

            perror("poll");
            break;
        }

        if (descriptors[0].revents & (POLLERR | POLLNVAL)) {
            printf("\nОшибка сетевого соединения.\n");
            break;
        }

        if (descriptors[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = recv(fd, buffer, sizeof(buffer), 0);

            if (n > 0) {
                fwrite(buffer, 1, (size_t)n, stdout);
                fflush(stdout);
                prompt_needed = 1;
            } else if (n == 0) {
                printf("\nСоединение с сервером закрыто.\n");
                break;
            } else if (errno != EINTR) {
                perror("recv");
                break;
            }
        }

        if (descriptors[1].revents & (POLLIN | POLLHUP)) {
            char chunk[128];

            ssize_t n = read(STDIN_FILENO, chunk, sizeof(chunk));

            if (n == 0) {
                printf("\nВвод завершён.\n");
                break;
            }

            if (n < 0) {
                if (errno == EINTR)
                    continue;

                perror("read");
                break;
            }

            for (ssize_t i = 0; i < n; i++) {
                char ch = chunk[i];

                if (ch == '\n') {
                    if (dropping) {
                        printf("Команда слишком длинная.\n");
                    } else {
                        input[input_used] = '\0';

                        if (input_used > 0 &&
                            input[input_used - 1] == '\r') {
                            input[input_used - 1] = '\0';
                        }

                        int result = process_command(fd, input);

                        if (result < 0) {
                            running = 0;
                            break;
                        }

                        if (result > 0) {
                            running = 0;
                            break;
                        }
                    }

                    input_used = 0;
                    dropping = 0;
                    prompt_needed = 1;
                    continue;
                }

                if (dropping)
                    continue;

                if (input_used + 1 < sizeof(input)) {
                    input[input_used++] = ch;
                } else {
                    input_used = 0;
                    dropping = 1;
                }
            }
        }

        if (descriptors[1].revents & (POLLERR | POLLNVAL))
            break;
    }

    shutdown(fd, SHUT_RDWR);
    close(fd);

    printf("Управляющая программа завершена.\n");

    return 0;
}