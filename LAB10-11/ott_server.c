/* 2022117156 박상준 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define FILE_REQ 0
#define FILE_SENDING 1
#define FILE_END 2
#define FILE_END_ACK 3

#define MAX_CLNT 256
#define BASIC_BUF 10
#define STANDARD_BUF 100
#define PREMIUM_BUF 1000

typedef struct {
    int command;
    int type;
    union {
        char basic_buf[BASIC_BUF];
        char standard_buf[STANDARD_BUF];
        char premium_buf[PREMIUM_BUF];
    } buf;
    int len;
} PACKET;

/* 고정 길이 PACKET을 전송한다. len은 패딩을 제외한 실제 파일 바이트 수다. */
_Static_assert(sizeof(int) == 4 && sizeof(PACKET) == 1012,
               "PACKET requires 32-bit int and the supplied layout");

void *handle_clnt(void *arg);
int send_msg(int sock, const PACKET *packet);
void error_handling(const char *msg);

int clnt_cnt = 0;
int clnt_socks[MAX_CLNT];
pthread_mutex_t mutx = PTHREAD_MUTEX_INITIALIZER;

/* 1: 전체 수신, 0: 패킷 경계에서 EOF, -1: 오류 또는 잘린 패킷 */
static int read_full(int sock, void *buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(sock, (char *)buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            if (done == 0) return 0;
            errno = EPROTO;
            return -1;
        }
        done += (size_t)n;
    }
    return 1;
}

static int write_full(int sock, const void *buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(sock, (const char *)buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        done += (size_t)n;
    }
    return 1;
}

static int recv_packet(int sock, PACKET *packet) {
    int result = read_full(sock, packet, sizeof(*packet));
    if (result != 1) return result;
    packet->command = (int)ntohl((uint32_t)packet->command);
    packet->type = (int)ntohl((uint32_t)packet->type);
    packet->len = (int)ntohl((uint32_t)packet->len);
    return 1;
}

/* 채팅 예제의 전체 방송 대신 요청한 클라이언트 한 명에게만 전송한다. */
int send_msg(int sock, const PACKET *packet) {
    PACKET wire = *packet;
    wire.command = (int)htonl((uint32_t)packet->command);
    wire.type = (int)htonl((uint32_t)packet->type);
    wire.len = (int)htonl((uint32_t)packet->len);
    return write_full(sock, &wire, sizeof(wire));
}

static size_t buffer_size(int type) {
    switch (type) {
        case 1: return BASIC_BUF;
        case 2: return STANDARD_BUF;
        case 3: return PREMIUM_BUF;
        default: return 0;
    }
}

static const char *type_name(int type) {
    switch (type) {
        case 1: return "Basic";
        case 2: return "Standard";
        case 3: return "Premium";
        default: return "Unknown";
    }
}

static char *packet_buffer(PACKET *packet) {
    switch (packet->type) {
        case 1: return packet->buf.basic_buf;
        case 2: return packet->buf.standard_buf;
        default: return packet->buf.premium_buf;
    }
}

static int parse_port(const char *text) {
    char *end;
    errno = 0;
    long port = strtol(text, &end, 10);
    if (errno || end == text || *end || port < 1 || port > 65535)
        error_handling("Port must be between 1 and 65535");
    return (int)port;
}

static void remove_clnt(int sock, int ack_received) {
    pthread_mutex_lock(&mutx);
    for (int i = 0; i < clnt_cnt; ++i) {
        if (clnt_socks[i] == sock) {
            for (int j = i; j + 1 < clnt_cnt; ++j)
                clnt_socks[j] = clnt_socks[j + 1];
            clnt_socks[--clnt_cnt] = -1;
            break;
        }
    }
    int result = close(sock);
    if (result == -1) {
        fprintf(stderr, "Client %d close() failed: %s\n", sock, strerror(errno));
    } else if (ack_received) {
        printf("[Rx] FILE_END_ACK from Client %d => clnt_sock: %d closed.\n",
               sock, sock);
    } else {
        printf("Client %d disconnected => clnt_sock: %d closed.\n", sock, sock);
    }
    pthread_mutex_unlock(&mutx);
}

int main(int argc, char *argv[]) {
    int serv_sock, clnt_sock;
    struct sockaddr_in serv_addr, clnt_addr;
    socklen_t clnt_addr_size;
    pthread_t t_id;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return EXIT_FAILURE;
    }
    int port = parse_port(argv[1]);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    serv_sock = socket(PF_INET, SOCK_STREAM, 0);
    if (serv_sock == -1) error_handling("socket() error");
    int reuse = 1;
    if (setsockopt(serv_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1)
        error_handling("setsockopt() error");

    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons((uint16_t)port);
    if (bind(serv_sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) == -1)
        error_handling("bind() error");
    if (listen(serv_sock, MAX_CLNT) == -1) error_handling("listen() error");
    printf("-----------------------\n K-OTT Service Server\n-----------------------\n");

    while (1) {
        clnt_addr_size = sizeof(clnt_addr);
        clnt_sock = accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_addr_size);
        if (clnt_sock == -1) {
            if (errno == EINTR) continue;
            perror("accept() error");
            continue;
        }

        /* 반복문의 지역 변수 주소를 넘기면 다음 accept와 경쟁하므로 개별 할당. */
        int *thread_sock = malloc(sizeof(*thread_sock));
        if (thread_sock == NULL) {
            perror("malloc() error");
            close(clnt_sock);
            continue;
        }
        *thread_sock = clnt_sock;
        pthread_mutex_lock(&mutx);
        if (clnt_cnt >= MAX_CLNT) {
            pthread_mutex_unlock(&mutx);
            fprintf(stderr, "Maximum number of clients reached\n");
            free(thread_sock);
            close(clnt_sock);
            continue;
        }
        clnt_socks[clnt_cnt++] = clnt_sock;
        char ip[INET_ADDRSTRLEN];
        const char *addr = inet_ntop(AF_INET, &clnt_addr.sin_addr, ip, sizeof(ip));
        printf("Connected client IP: %s , clnt_sock=%d\n",
               addr ? addr : "unknown", clnt_sock);
        pthread_mutex_unlock(&mutx);

        int err = pthread_create(&t_id, NULL, handle_clnt, thread_sock);
        if (err != 0) {
            fprintf(stderr, "pthread_create(): %s\n", strerror(err));
            free(thread_sock);
            remove_clnt(clnt_sock, 0);
            continue;
        }
        err = pthread_detach(t_id);
        if (err != 0) {
            fprintf(stderr, "pthread_detach(): %s\n", strerror(err));
            pthread_join(t_id, NULL);
        }
    }
    close(serv_sock);
    return EXIT_SUCCESS;
}

void *handle_clnt(void *arg) {
    int clnt_sock = *((int *)arg);
    free(arg);
    int file_fd = -1;
    int ack_received = 0;
    PACKET packet;
    uint64_t total_tx = 0;

    int result = recv_packet(clnt_sock, &packet);
    if (result != 1) {
        if (result == -1) perror("FILE_REQ read() error");
        goto cleanup;
    }
    int type = packet.type;
    size_t capacity = buffer_size(type);
    if (packet.command != FILE_REQ || capacity == 0 || packet.len != 0) {
        fprintf(stderr, "Client %d: invalid FILE_REQ\n", clnt_sock);
        goto cleanup;
    }
    /* 파일도 스레드마다 열어 읽기 위치를 독립적으로 유지한다. */
    file_fd = open("hw09.mp4", O_RDONLY);
    if (file_fd == -1) {
        perror("open(hw09.mp4) error");
        goto cleanup;
    }
    for (;;) {
        memset(&packet, 0, sizeof(packet));
        packet.command = FILE_SENDING;
        packet.type = type;
        ssize_t n;
        do {
            n = read(file_fd, packet_buffer(&packet), capacity);
        } while (n == -1 && errno == EINTR);
        if (n == -1) {
            perror("file read() error");
            goto cleanup;
        }
        if (n == 0) break;
        packet.len = (int)n;
        if (send_msg(clnt_sock, &packet) == -1) {
            perror("FILE_SENDING write() error");
            goto cleanup;
        }
        total_tx += (uint64_t)n;
    }
    close(file_fd);
    file_fd = -1;
    memset(&packet, 0, sizeof(packet));
    packet.command = FILE_END;
    packet.type = type;
    if (send_msg(clnt_sock, &packet) == -1) {
        perror("FILE_END write() error");
        goto cleanup;
    }
    printf("Total Tx Bytes: %" PRIu64 " to Client %d (%s)\n",
           total_tx, clnt_sock, type_name(type));

    result = recv_packet(clnt_sock, &packet);
    if (result == 1 && packet.command == FILE_END_ACK &&
        packet.type == type && packet.len == 0) {
        ack_received = 1;
    } else if (result == -1) {
        perror("FILE_END_ACK read() error");
    } else {
        fprintf(stderr, "Client %d: missing or invalid FILE_END_ACK\n", clnt_sock);
    }

cleanup:
    if (file_fd != -1) close(file_fd);
    remove_clnt(clnt_sock, ack_received);
    return NULL;
}

void error_handling(const char *msg) {
    fputs(msg, stderr);
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}

