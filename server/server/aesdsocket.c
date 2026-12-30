#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>

#define PORT 9000
#define BACKLOG 10
#define DATA_FILE "/var/tmp/aesdsocketdata"
#define RECV_BUF_SIZE 1024
#define SEND_BUF_SIZE 4096

static volatile sig_atomic_t caught_signal = 0;
static int server_fd = -1;

static void signal_handler(int signo)
{
    caught_signal = signo;
}

static int setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) != 0) {
        return -1;
    }
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        return -1;
    }
    return 0;
}

static int daemonize_after_bind(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid > 0) {
        _exit(EXIT_SUCCESS);
    }

    if (setsid() < 0) {
        return -1;
    }

    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid > 0) {
        _exit(EXIT_SUCCESS);
    }

    if (chdir("/") != 0) {
        return -1;
    }

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) {
            close(devnull);
        }
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int append_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, p + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

static int send_file_contents(int client_fd)
{
    int data_fd = open(DATA_FILE, O_RDONLY);
    if (data_fd < 0) {
        return -1;
    }

    char *buf = malloc(SEND_BUF_SIZE);
    if (!buf) {
        close(data_fd);
        return -1;
    }

    int rc = 0;
    while (true) {
        ssize_t n = read(data_fd, buf, SEND_BUF_SIZE);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        if (n == 0) {
            break;
        }
        if (send_all(client_fd, buf, (size_t)n) != 0) {
            rc = -1;
            break;
        }
    }

    free(buf);
    close(data_fd);
    return rc;
}

static void handle_client(int client_fd, const char *client_ip)
{
    syslog(LOG_INFO, "Accepted connection from %s", client_ip);

    char *pkt = NULL;
    size_t pkt_len = 0;
    size_t pkt_cap = 0;

    char recv_buf[RECV_BUF_SIZE];

    while (!caught_signal) {
        ssize_t n = recv(client_fd, recv_buf, sizeof(recv_buf), 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }

        size_t offset = 0;
        while (offset < (size_t)n) {
            char *nl = memchr(recv_buf + offset, '\n', (size_t)n - offset);
            size_t chunk_len = nl ? (size_t)(nl - (recv_buf + offset)) + 1
                                   : (size_t)n - offset;

            if (pkt_len + chunk_len + 1 > pkt_cap) {
                size_t new_cap = pkt_cap == 0 ? 1024 : pkt_cap * 2;
                while (new_cap < pkt_len + chunk_len + 1) {
                    new_cap *= 2;
                }
                char *tmp = realloc(pkt, new_cap);
                if (!tmp) {
                    pkt_len = 0;
                    offset += chunk_len;
                    continue;
                }
                pkt = tmp;
                pkt_cap = new_cap;
            }

            memcpy(pkt + pkt_len, recv_buf + offset, chunk_len);
            pkt_len += chunk_len;
            offset += chunk_len;

            if (nl != NULL) {
                int data_fd = open(DATA_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644);
                if (data_fd >= 0) {
                    if (append_all(data_fd, pkt, pkt_len) == 0) {
                        close(data_fd);
                        (void)send_file_contents(client_fd);
                    } else {
                        close(data_fd);
                    }
                }
                pkt_len = 0;
            }
        }
    }

    free(pkt);
    close(client_fd);
    syslog(LOG_INFO, "Closed connection from %s", client_ip);
}

int main(int argc, char *argv[])
{
    bool daemon_mode = false;
    int opt;
    while ((opt = getopt(argc, argv, "d")) != -1) {
        switch (opt) {
        case 'd':
            daemon_mode = true;
            break;
        default:
            return -1;
        }
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);

    if (setup_signals() != 0) {
        closelog();
        return -1;
    }

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        closelog();
        return -1;
    }

    int optval = 1;
    (void)setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(server_fd);
        server_fd = -1;
        closelog();
        return -1;
    }

    if (listen(server_fd, BACKLOG) != 0) {
        close(server_fd);
        server_fd = -1;
        closelog();
        return -1;
    }

    if (daemon_mode) {
        if (daemonize_after_bind() != 0) {
            close(server_fd);
            server_fd = -1;
            closelog();
            return -1;
        }
    }

    while (!caught_signal) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        char client_ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));

        handle_client(client_fd, client_ip);
    }

    syslog(LOG_INFO, "Caught signal, exiting");

    if (server_fd >= 0) {
        close(server_fd);
        server_fd = -1;
    }
    unlink(DATA_FILE);
    closelog();
    return 0;
}
