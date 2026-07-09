/**
 * K230 Small Core HTTP Frame Pusher v2 - Persistent connection
 * Compile: riscv64-unknown-linux-gnu-gcc -static -O2 -o http_push http_push.c
 * Usage: ./http_push /sharefs/frame.jpg http://10.20.158.49:8080/api/push_frame
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int sock = -1;
static char request[2048];
static char host_buf[256];
static char path_buf[256];
static int port;

static int connect_server(void)
{
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(host_buf);

    /* Fast timeout for LAN */
    struct timeval tv = {2, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Enable 1 for lower latency */
    int flag = 1;
    setsockopt(sock, IPPROTO_TCP, 1, &flag, sizeof(flag));

    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(sock); sock = -1; return -1;
    }
    return 0;
}

static int push_frame(const unsigned char *buf, int fsize)
{
    int retry = 2;
    while (retry-- > 0) {
        if (sock < 0 && connect_server() < 0) {
            usleep(100000);
            continue;
        }

        snprintf(request, sizeof(request),
            "POST %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Content-Type: image/jpeg\r\n"
            "Content-Length: %d\r\n"
            "Connection: keep-alive\r\n"
            "\r\n", path_buf, host_buf, fsize);

        /* Send header + body in one shot */
        int total = 0, len = strlen(request);
        while (total < len) {
            int n = send(sock, request + total, len - total, 0);
            if (n <= 0) { close(sock); sock = -1; break; }
            total += n;
        }
        if (sock < 0) continue;

        total = 0;
        while (total < fsize) {
            int n = send(sock, buf + total, fsize - total, 0);
            if (n <= 0) { close(sock); sock = -1; break; }
            total += n;
        }
        if (sock < 0) continue;

        /* Drain response (don't care about content, just clear buffer) */
        char rbuf[256];
        int drained = 0;
        while (drained < 3) {
            int n = recv(sock, rbuf, sizeof(rbuf), 0x40);
            if (n <= 0) { drained++; break; }
            /* Check for end of headers */
            for (int i = 0; i < n - 3; i++) {
                if (rbuf[i] == '\r' && rbuf[i+1] == '\n' &&
                    rbuf[i+2] == '\r' && rbuf[i+3] == '\n') drained = 3;
            }
        }
        return 0;
    }
    return -1;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("Usage: %s <file.jpg> [http://host:port/path]\n", argv[0]);
        return 1;
    }
    const char *filepath = argv[1];
    const char *url = argc > 2 ? argv[2] : "http://10.20.158.49:8080/api/push_frame";

    /* Parse URL */
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    char *slash = strchr(p, '/');
    if (slash) { strncpy(path_buf, slash, sizeof(path_buf)-1); *slash = 0; }
    else strcpy(path_buf, "/");
    char *colon = strchr(p, ':');
    if (colon) { *colon = 0; port = atoi(colon+1); }
    else port = 80;
    strncpy(host_buf, p, sizeof(host_buf)-1);

    printf("[push_v2] %s:%d%s <- %s (persistent)\n", host_buf, port, path_buf, filepath);

    /* Pre-allocate read buffer */
    unsigned char *buf = malloc(256 * 1024);
    if (!buf) { perror("malloc"); return 1; }

    int last_size = 0, pushed = 0;
    while (1) {
        if (access(filepath, R_OK) == 0) {
            FILE *fp = fopen(filepath, "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                int sz = ftell(fp);
                if (sz > 500 && sz != last_size && sz < 250000) {
                    fseek(fp, 0, SEEK_SET);
                    int n = fread(buf, 1, sz, fp);
                    if (n == sz && push_frame(buf, sz) == 0) {
                        last_size = sz;
                        pushed++;
                    }
                }
                fclose(fp);
            }
        }
        usleep(5000);  /* 5ms = up to 200 checks/sec */
        if (pushed > 0 && pushed % 300 == 0) {
            printf("[push_v2] %d frames pushed\n", pushed);
        }
    }
    free(buf);
    return 0;
}
