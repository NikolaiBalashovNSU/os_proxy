#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define BUF_SIZE 8192

typedef struct {
    int from_fd;
    int to_fd;
} pipe_args_t;


void ignore_sigpipe() {
    signal(SIGPIPE, SIG_IGN);//чтобы прога не завершилась когда соединение пропадет
}

int write_all(int fd, const char *buf, int len) {//пишем всю длинну гврантировано 
    int total = 0;
    while (total < len) {
        int n = write(fd, buf + total, len - total);
        if (n <= 0) return -1;
        total += n;
    }
    return total;
}

int read_line(int fd, char *buf, int max_len) {//читаем строку по байту пока не встретим \r\n
    int i = 0;
    char c;
    while (i < max_len - 1) {
        int n = read(fd, &c, 1);
        if (n <= 0) return -1;
        if (c == '\r') {
            n = read(fd, &c, 1);
            if (n <= 0) return -1;
            if (c == '\n') break;
            buf[i++] = '\r';
            if (i < max_len - 1) buf[i++] = c;
        } else {
            buf[i++] = c;
        }
    }
    buf[i] = '\0';
    return i;
}

void send_error(int fd, int code, const char *msg) {//я думаю итак понятно что отравляешь ошибку и закрывает соединение
    char buf[512];
    int len = snprintf(buf, sizeof(buf), 
        "HTTP/1.0 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", code, msg);
    write_all(fd, buf, len);
}

void *pipe_data(void *arg) {//ситаем по 8кб и сразу записываем в сокет
    pipe_args_t *p = (pipe_args_t *)arg;
    char buf[BUF_SIZE];
    int n;
    while ((n = read(p->from_fd, buf, sizeof(buf))) > 0) {
        if (write_all(p->to_fd, buf, n) < 0) break;
    }
    shutdown(p->to_fd, SHUT_WR);//tcp пакет с сообщением о завершении записи
    return NULL;
}


void *handle_client(void *arg) {
    int client_fd = *(int *)arg;
    free(arg);

    int server_fd = -1;
    char request_line[BUF_SIZE];
    char method[16], url[2048], version[16];
    char host[256] = {0}, port[16] = "80", path[2048] = "/";

    if (read_line(client_fd, request_line, sizeof(request_line)) <= 0) {//читаем первую строку
        goto cleanup;
    }

    if (sscanf(request_line, "%15s %2047s %15s", method, url, version) != 3) {//режем строку на метод юрл и версию
        send_error(client_fd, 400, "Bad Request");
        goto cleanup;
    }

    char *p = strstr(url, "://");//парсим url
    if (!p) {
        send_error(client_fd, 400, "Bad Request");
        goto cleanup;
    }
    p += 3;
    
    char *slash = strchr(p, '/');
    if (slash) {
        snprintf(path, sizeof(path), "%s", slash);
        int hlen = slash - p;
        if (hlen >= (int)sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
    } else {
        snprintf(host, sizeof(host), "%s", p);
    }

    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
        snprintf(port, sizeof(port), "%s", colon + 1);
    }

    printf("[Поток %lu] Запрос к %s:%s%s\n", pthread_self(), host, port, path);

    struct addrinfo hints = {0}, *res;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    
    if (getaddrinfo(host, port, &hints, &res) != 0) {//резолв
        send_error(client_fd, 502, "Bad Gateway");
        goto cleanup;
    }

    server_fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (server_fd < 0 || connect(server_fd, res->ai_addr, res->ai_addrlen) < 0) {//подклбчение
        freeaddrinfo(res);
        send_error(client_fd, 502, "Bad Gateway");
        goto cleanup;
    }
    freeaddrinfo(res);

    char req[4096];
    snprintf(req, sizeof(req), "%s %s %s\r\nHost: %s\r\n", method, path, version, host);//формируем запрос  
    write_all(server_fd, req, strlen(req));

    char line[BUF_SIZE];//пересылка заголовков
    while (read_line(client_fd, line, sizeof(line)) > 0) {
        if (strncasecmp(line, "Connection:", 11) == 0 || 
            strncasecmp(line, "Proxy-Connection:", 17) == 0) {
            continue;
        }
        write_all(server_fd, line, strlen(line));
        write_all(server_fd, "\r\n", 2);
    }
    write_all(server_fd, "Connection: close\r\n\r\n", 23);

    pipe_args_t args1 = {client_fd, server_fd};//дата пайпинг из клиента в сервер и наоборот
    pipe_args_t args2 = {server_fd, client_fd};
    pthread_t t1, t2;

    pthread_create(&t1, NULL, pipe_data, &args1);
    pthread_create(&t2, NULL, pipe_data, &args2);

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

cleanup:
    if (server_fd >= 0) close(server_fd);
    close(client_fd);
    return NULL;
}


int main(int argc, char *argv[]) {
    if (argc != 2) {
    fprintf(stderr, "Использование: %s <port>\n", argv[0]);
    return EXIT_FAILURE;
    }

    char *end;
    long port = strtol(argv[1], &end, 10);

    if (*end != '\0' || port < 1 || port > 65535) {
        fprintf(stderr, "Ошибка: некорректный порт\n");
        return EXIT_FAILURE;
    }
        ignore_sigpipe();

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);//создаем слушающий сокет
    if (listen_fd < 0) {
        perror("socket");
        exit(EXIT_FAILURE);
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));//Позволяет перезапускать сервер без ошибки Address already in use

    struct sockaddr_in addr = {0};//настройка сокета
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind (порт занят или недоступен)");
        close(listen_fd);
        exit(EXIT_FAILURE);
    }

    if (listen(listen_fd, 128) < 0) {
        perror("listen");
        close(listen_fd);
        exit(EXIT_FAILURE);
    }

    printf("HTTP/1.0 Прокси запущен на порту %ld. Ожидание подключений...\n", port);

    while (1) {//цикл для приема подклбчений
        int *client_fd = malloc(sizeof(int));
        if (!client_fd) continue;

        *client_fd = accept(listen_fd, NULL, NULL);
        if (*client_fd < 0) {
            free(client_fd);
            continue;
        }

        pthread_t tid;
        if (pthread_create(&tid, NULL, handle_client, client_fd) != 0) {//создание потока для обработки
            close(*client_fd);
            free(client_fd);
            continue;
        }
        pthread_detach(tid);
    }

    close(listen_fd);
    return 0;
}




//конец 
