/* 2022117156 박상준 */

#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <time.h>
#include <pthread.h>

#define FILE_REQ 0
#define FILE_SENDING 1
#define FILE_END 2
#define FILE_END_ACK 3

#define MAX_CLNT 256
#define BASIC_BUF 10
#define STANDARD_BUF 100
#define PREMIUM_BUF 1000

void *handle_clnt(void *arg);
void send_msg(char *msg, int len);
void error_handling(char *msg);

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

int clnt_cnt = 0;
int clnt_socks[MAX_CLNT];
pthread_mutex_t mutx;

int main(int argc, char* argv[]) {
    int serv_sock, clnt_sock;
    struct sockaddr_in serv_addr, clnt_addr;
    socklen_t clnt_addr_size;
    pthread_t t_id;

    if(argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n",
                argv[0]);
        exit(EXIT_FAILURE);
    }
    pthread_mutex_init(&mutx, NULL);
    serv_sock = socket(PF_INET, SOCK_STREAM, 0);

    memset(&serv_addr, 0, sizeof(serv_addr));

    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port=htons(atoi(argv[1]));

    if (bind(serv_sock,
            (struct sockaddr*) &serv_addr,
            sizeof(serv_addr)) == -1)
        error_handling("bind() error");

    if (listen(serv_sock, 5) == -1) {
        error_handling("listen() error");
    }

    while (1) {
        clnt_addr_size = sizeof(clnt_addr);
        clnt_sock = accept(
                serv_sock,
                (struct sockaddr*)&clnt_addr,
                &clnt_addr_size);

        pthread_mutex_lock(&mutx);
        clnt_socks[clnt_cnt++] = clnt_sock;
        pthread_mutex_unlock(&mutx);

        pthread_create(&t_id, NULL, handle_clnt,
                    (void*)&clnt_sock);
        pthread_detach(t_id);

        printf("Connected client IP: %s	\n",
                inet_ntoa(clnt_addr.sin_addr));
    }
    close(serv_sock);
    return EXIT_SUCCESS;
}

void *handle_clnt(void *arg) {
    /* 보이드 포인터를 정수 포인터로 형변환,
     * 바꾼 정수 포인터의 값을 할당 */
    int clnt_sock =* ((int*)arg);
    int str_len = 0;
    char msg[BASIC_BUF];
    while ((str_len = read(
                clnt_sock,
                msg,
                sizeof(msg))) != 0)
        send_msg(msg, str_len);

    pthread_mutex_lock(&mutx);

    for (int i = 0; clnt_cnt; i++) {
        if (clnt_sock == clnt_socks[i]) {
            while (i < clnt_cnt) {
                clnt_socks[i] = clnt_socks[i+1];
                i++;
            }
            break;
        }
    }
    clnt_cnt--;
    pthread_mutex_unlock(&mutx);
    close(clnt_sock);
    return NULL;
}

void send_msg(char *msg, int len) {
    pthread_mutex_lock(&mutx);
    for (int i = 0; i < clnt_cnt; i++)
        write(clnt_socks[i], msg, len);
    pthread_mutex_unlock(&mutx);
}

void error_handling(char *msg) {
    fputs(msg, stderr);
    fputc('\n', stderr);
    exit(1);
}
