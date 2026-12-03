/* 2022117156 박상준 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FILE_REQ 0
#define FILE_SENDING 1
#define FILE_END 2
#define FILE_END_ACK 3
#define NAME_SIZE 20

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

_Static_assert(sizeof(int) == 4 && sizeof(PACKET) == 1012,
               "PACKET requires 32-bit int and the supplied layout");

typedef struct {
    int sock;
    int type;
    int requested;
    int status;
    struct timespec start;
} CLIENT;

void *send_msg(void *arg);
void *recv_msg(void *arg);
void error_handling(const char *msg);

char name[NAME_SIZE] = "[DEFAULT]";

/* TCP read/write 한 번은 PACKET 한 개의 전송을 보장하지 않는다. */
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

static int send_packet(int sock, const PACKET *packet) {
    PACKET wire = *packet;
    wire.command = (int)htonl((uint32_t)packet->command);
    wire.type = (int)htonl((uint32_t)packet->type);
    wire.len = (int)htonl((uint32_t)packet->len);
    return write_full(sock, &wire, sizeof(wire));
}

static int recv_packet(int sock, PACKET *packet) {
    int result = read_full(sock, packet, sizeof(*packet));
    if (result != 1) return result;
    packet->command = (int)ntohl((uint32_t)packet->command);
    packet->type = (int)ntohl((uint32_t)packet->type);
    packet->len = (int)ntohl((uint32_t)packet->len);
    return 1;
}

static int buffer_size(int type) {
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

static int parse_port(const char *text) {
    char *end;
    errno = 0;
    long port = strtol(text, &end, 10);
    if (errno || end == text || *end || port < 1 || port > 65535)
        error_handling("Port must be between 1 and 65535");
    return (int)port;
}

/* 0은 입력 EOF. 잘못된 입력은 남은 줄을 비우고 다시 받는다. */
static int menu_choice(const char *prompt, int maximum) {
    char line[128];
    for (;;) {
        fputs(prompt, stdout);
        fflush(stdout);
        if (fgets(line, sizeof(line), stdin) == NULL) return 0;
        if (strchr(line, '\n') == NULL && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {}
            puts("Invalid choice. Try again.");
            continue;
        }
        char *end;
        errno = 0;
        long choice = strtol(line, &end, 10);
        int has_number = end != line;
        while (isspace((unsigned char)*end)) ++end;
        if (!errno && has_number && *end == '\0' && choice >= 1 && choice <= maximum)
            return (int)choice;
        puts("Invalid choice. Try again.");
    }
}

int main(int argc, char *argv[]) {
    int sock;
    struct sockaddr_in serv_addr;
    pthread_t snd_thread, rcv_thread;

    /* 과제 실행 형식과 원본의 선택적 <name> 인자를 모두 지원한다. */
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "Usage: %s <IP> <port> [name]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc == 4) snprintf(name, sizeof(name), "[%s]", argv[3]);
    int port = parse_port(argv[2]);
    signal(SIGPIPE, SIG_IGN);
    sock = socket(PF_INET, SOCK_STREAM, 0);
    if (sock == -1) error_handling("socket() error");
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    if (inet_pton(AF_INET, argv[1], &serv_addr.sin_addr) != 1)
        error_handling("Invalid IPv4 address");
    serv_addr.sin_port = htons((uint16_t)port);
    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) == -1)
        error_handling("connect() error");

    CLIENT client = {.sock = sock, .status = EXIT_FAILURE};
    int err = pthread_create(&snd_thread, NULL, send_msg, &client);
    if (err != 0) {
        fprintf(stderr, "pthread_create(send): %s\n", strerror(err));
        close(sock);
        return EXIT_FAILURE;
    }
    /* 요청 스레드를 join한 뒤 수신 스레드를 시작하므로 공유 필드 경쟁이 없다.
     * 서버가 먼저 보낸 데이터는 TCP 수신 버퍼에서 기다린다. */
    err = pthread_join(snd_thread, NULL);
    if (err != 0) error_handling("pthread_join(send) error");
    if (client.requested) {
        err = pthread_create(&rcv_thread, NULL, recv_msg, &client);
        if (err != 0) {
            fprintf(stderr, "pthread_create(receive): %s\n", strerror(err));
            close(sock);
            return EXIT_FAILURE;
        }
        err = pthread_join(rcv_thread, NULL);
        if (err != 0) error_handling("pthread_join(receive) error");
    }
    if (close(sock) == -1) {
        perror("close() error");
        return EXIT_FAILURE;
    }
    puts("Client closed");
    return client.status;
}

void *send_msg(void *arg) {
    CLIENT *client = arg;
    for (;;) {
        puts("-----------------------------------------------\n"
             "                 K-OTT Service\n"
             "-----------------------------------------------\n"
             "Choose a subscribe type\n"
             "-----------------------------------------------");
        int type = menu_choice("1: Basic, 2: Standard, 3: Premium, 4: quit: ", 4);
        if (type == 0 || type == 4) {
            puts("Exit program");
            client->status = EXIT_SUCCESS;
            return NULL;
        }
        puts("-----------------------------------------------");
        int action = menu_choice("1. Download, 2: Back to Main menu: ", 2);
        if (action == 0) {
            puts("Exit program");
            client->status = EXIT_SUCCESS;
            return NULL;
        }
        if (action == 2) continue;

        client->type = type;
        PACKET packet;
        memset(&packet, 0, sizeof(packet));
        packet.command = FILE_REQ;
        packet.type = type;
        printf("\nSubscriber: %s (buffer: %d bytes)\n", type_name(type), buffer_size(type));
        fflush(stdout);
        if (clock_gettime(CLOCK_MONOTONIC, &client->start) == -1) {
            perror("clock_gettime() error");
            return NULL;
        }
        if (send_packet(client->sock, &packet) == -1) {
            perror("FILE_REQ write() error");
            return NULL;
        }
        client->requested = 1;
        return NULL;
    }
}

void *recv_msg(void *arg) {
    CLIENT *client = arg;
    PACKET packet;
    uint64_t total_rx = 0;
    unsigned int dots = 0;
    int capacity = buffer_size(client->type);

    for (;;) {
        int result = recv_packet(client->sock, &packet);
        if (result != 1) {
            if (result == -1) perror("packet read() error");
            else fprintf(stderr, "Server disconnected before FILE_END\n");
            return NULL;
        }
        if (packet.type != client->type || packet.len < 0 || packet.len > capacity) {
            fprintf(stderr, "Invalid packet type or payload length\n");
            return NULL;
        }
        if (packet.command == FILE_SENDING && packet.len > 0) {
            total_rx += (uint64_t)packet.len;
            putchar('.');
            if (++dots == 80) {
                putchar('\n');
                dots = 0;
            }
            fflush(stdout);
            continue;
        }
        if (packet.command != FILE_END || packet.len != 0) {
            fprintf(stderr, "Unexpected command or payload length\n");
            return NULL;
        }

        struct timespec end;
        if (clock_gettime(CLOCK_MONOTONIC, &end) == -1) {
            perror("clock_gettime() error");
            return NULL;
        }
        double elapsed_ms = (double)(end.tv_sec - client->start.tv_sec) * 1000.0 +
                            (double)(end.tv_nsec - client->start.tv_nsec) / 1000000.0;
        memset(&packet, 0, sizeof(packet));
        packet.command = FILE_END_ACK;
        packet.type = client->type;
        if (send_packet(client->sock, &packet) == -1) {
            perror("FILE_END_ACK write() error");
            return NULL;
        }
        printf("\nFile Transmission Finished\nTotal received bytes: %" PRIu64
               "\nDownloading time: %.3f msec\n", total_rx, elapsed_ms);
        client->status = EXIT_SUCCESS;
        return NULL;
    }
}

void error_handling(const char *msg) {
    fputs(msg, stderr);
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}

