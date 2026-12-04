#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUF_SIZE 4096
#define MAX_NAME 512
#define MAX_PATH 4096

struct lock_entry
{
    char name[MAX_NAME];
    int readers;
    int writers;
    struct lock_entry *next;
};

struct open_file
{
    int cfd;
    int os_fd;
    char mode;
    char name[MAX_NAME];
    struct open_file *next;
};

struct conn_buf
{
    int sock;
    unsigned char buf[BUF_SIZE];
    int pos;
    int end;
};

char *root_dir = NULL;
struct lock_entry *locks = NULL;
pthread_mutex_t lock_mtx = PTHREAD_MUTEX_INITIALIZER;

int next_byte(struct conn_buf *cb)
{
    if (cb->pos >= cb->end)
    {
        ssize_t n = read(cb->sock, cb->buf, sizeof(cb->buf));
        if (n <= 0)
        {
            return -1;
        }
        cb->pos = 0;
        cb->end = (int)n;
    }
    return cb->buf[cb->pos++];
}

int read_field(struct conn_buf *cb, char *out, int cap)
{
    int i = 0;
    int too_long = 0;

    while (1)
    {
        int c = next_byte(cb);
        if (c < 0)
        {
            return -1;
        }
        if (c == '|')
        {
            out[i] = '\0';
            return too_long ? -2 : i;
        }
        if (i < cap - 1)
        {
            out[i++] = (char)c;
        }
        else
        {
            too_long = 1;
        }
    }
}

int send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n <= 0)
        {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

int send_err(int fd, const char *code)
{
    char msg[16];
    int n = snprintf(msg, sizeof(msg), "ER|%s|", code);
    return send_all(fd, msg, (size_t)n);
}

int send_tx(int fd, const char *data, size_t len)
{
    char hdr[64];
    int n = snprintf(hdr, sizeof(hdr), "TX|%zu|", len);
    if (send_all(fd, hdr, (size_t)n) < 0)
    {
        return -1;
    }
    if (len > 0 && send_all(fd, data, len) < 0)
    {
        return -1;
    }
    return send_all(fd, "|", 1);
}

int parse_int(const char *s, int *out)
{
    if (!s[0])
    {
        return 0;
    }

    int val = 0;
    for (int i = 0; s[i]; i++)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return 0;
        }
        int d = s[i] - '0';
        if (val > (INT_MAX - d) / 10)
        {
            return 0;
        }
        val = val * 10 + d;
    }

    *out = val;
    return 1;
}

struct lock_entry *find_lock(const char *name)
{
    for (struct lock_entry *cur = locks; cur; cur = cur->next)
    {
        if (strcmp(cur->name, name) == 0)
        {
            return cur;
        }
    }
    return NULL;
}

void release_lock(const char *name, char mode)
{
    struct lock_entry *prev = NULL;
    struct lock_entry *cur = locks;

    while (cur)
    {
        if (strcmp(cur->name, name) == 0)
        {
            if (mode == 'R' && cur->readers > 0)
            {
                cur->readers--;
            }
            else if (mode == 'W' && cur->writers > 0)
            {
                cur->writers--;
            }

            if (cur->readers == 0 && cur->writers == 0)
            {
                if (prev)
                {
                    prev->next = cur->next;
                }
                else
                {
                    locks = cur->next;
                }
                free(cur);
            }
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

struct open_file *find_file(struct open_file *head, int cfd)
{
    for (struct open_file *cur = head; cur; cur = cur->next)
    {
        if (cur->cfd == cfd)
        {
            return cur;
        }
    }
    return NULL;
}

int do_list(int sock)
{
    pthread_mutex_lock(&lock_mtx);

    DIR *dir = opendir(root_dir);
    if (!dir)
    {
        pthread_mutex_unlock(&lock_mtx);
        return send_err(sock, "10");
    }

    size_t cap = 256;
    size_t used = 0;
    char *out = malloc(cap);
    if (!out)
    {
        closedir(dir);
        pthread_mutex_unlock(&lock_mtx);
        return send_err(sock, "00");
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
        {
            continue;
        }

        char path[MAX_PATH];
        int plen = snprintf(path, sizeof(path), "%s/%s", root_dir, ent->d_name);
        if (plen < 0 || plen >= (int)sizeof(path))
        {
            continue;
        }

        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        {
            continue;
        }

        char status = '-';
        struct lock_entry *le = find_lock(ent->d_name);
        if (le)
        {
            if (le->writers > 0)
            {
                status = 'w';
            }
            else if (le->readers > 0)
            {
                status = 'r';
            }
        }

        size_t need = strlen(ent->d_name) + 3;
        if (used + need + 1 > cap)
        {
            while (used + need + 1 > cap)
            {
                cap *= 2;
            }
            char *tmp = realloc(out, cap);
            if (!tmp)
            {
                free(out);
                closedir(dir);
                pthread_mutex_unlock(&lock_mtx);
                return send_err(sock, "00");
            }
            out = tmp;
        }

        used += (size_t)snprintf(out + used, cap - used, "%c %s\n", status, ent->d_name);
    }

    closedir(dir);
    pthread_mutex_unlock(&lock_mtx);

    int res = send_tx(sock, out, used);
    free(out);
    return res;
}

int do_open(struct conn_buf *cb, struct open_file **files)
{
    char mode_s[16];
    char fd_s[32];
    char name[MAX_NAME];

    int mlen = read_field(cb, mode_s, sizeof(mode_s));
    int flen = read_field(cb, fd_s, sizeof(fd_s));
    int nlen = read_field(cb, name, sizeof(name));
    if (mlen == -1 || flen == -1 || nlen == -1)
    {
        return -1;
    }

    int cfd;
    if (mlen != 1 || (mode_s[0] != 'R' && mode_s[0] != 'W') ||
        flen <= 0 || !parse_int(fd_s, &cfd) ||
        nlen <= 0 || strchr(name, '/') != NULL ||
        strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    {
        return send_err(cb->sock, "01");
    }

    if (find_file(*files, cfd) != NULL)
    {
        return send_err(cb->sock, "15");
    }

    char mode = mode_s[0];
    char path[MAX_PATH];
    int plen = snprintf(path, sizeof(path), "%s/%s", root_dir, name);
    if (plen < 0 || plen >= (int)sizeof(path))
    {
        return send_err(cb->sock, "10");
    }

    pthread_mutex_lock(&lock_mtx);

    struct lock_entry *le = find_lock(name);
    if (le)
    {
        if (le->writers > 0)
        {
            pthread_mutex_unlock(&lock_mtx);
            return send_err(cb->sock, "14");
        }
        if (mode == 'W' && le->readers > 0)
        {
            pthread_mutex_unlock(&lock_mtx);
            return send_err(cb->sock, "13");
        }
    }

    int os_fd;
    if (mode == 'R')
    {
        os_fd = open(path, O_RDONLY);
    }
    else
    {
        os_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }

    if (os_fd < 0)
    {
        int err = errno;
        pthread_mutex_unlock(&lock_mtx);
        return send_err(cb->sock, err == ENOENT ? "11" : "10");
    }

    struct stat st;
    if (fstat(os_fd, &st) < 0 || !S_ISREG(st.st_mode))
    {
        close(os_fd);
        pthread_mutex_unlock(&lock_mtx);
        return send_err(cb->sock, "10");
    }

    struct open_file *of = malloc(sizeof(*of));
    if (!of)
    {
        close(os_fd);
        pthread_mutex_unlock(&lock_mtx);
        return send_err(cb->sock, "00");
    }

    if (!le)
    {
        le = malloc(sizeof(*le));
        if (!le)
        {
            free(of);
            close(os_fd);
            pthread_mutex_unlock(&lock_mtx);
            return send_err(cb->sock, "00");
        }
        snprintf(le->name, sizeof(le->name), "%s", name);
        le->readers = 0;
        le->writers = 0;
        le->next = locks;
        locks = le;
    }

    if (mode == 'R')
    {
        le->readers++;
    }
    else
    {
        le->writers++;
    }

    pthread_mutex_unlock(&lock_mtx);

    of->cfd = cfd;
    of->os_fd = os_fd;
    of->mode = mode;
    snprintf(of->name, sizeof(of->name), "%s", name);
    of->next = *files;
    *files = of;

    return send_all(cb->sock, "OK|", 3);
}

int do_close(struct conn_buf *cb, struct open_file **files)
{
    char fd_s[32];
    int flen = read_field(cb, fd_s, sizeof(fd_s));
    if (flen == -1)
    {
        return -1;
    }

    int cfd;
    if (flen <= 0 || !parse_int(fd_s, &cfd))
    {
        return send_err(cb->sock, "01");
    }

    struct open_file *prev = NULL;
    struct open_file *cur = *files;
    while (cur)
    {
        if (cur->cfd == cfd)
        {
            if (prev)
            {
                prev->next = cur->next;
            }
            else
            {
                *files = cur->next;
            }

            pthread_mutex_lock(&lock_mtx);
            close(cur->os_fd);
            release_lock(cur->name, cur->mode);
            pthread_mutex_unlock(&lock_mtx);

            free(cur);
            return send_all(cb->sock, "OK|", 3);
        }
        prev = cur;
        cur = cur->next;
    }

    return send_err(cb->sock, "12");
}

int do_read(struct conn_buf *cb, struct open_file *files)
{
    char fd_s[32];
    char len_s[32];
    int flen = read_field(cb, fd_s, sizeof(fd_s));
    int llen = read_field(cb, len_s, sizeof(len_s));
    if (flen == -1 || llen == -1)
    {
        return -1;
    }

    int cfd, nbytes;
    if (flen <= 0 || llen <= 0 || !parse_int(fd_s, &cfd) || !parse_int(len_s, &nbytes))
    {
        return send_err(cb->sock, "01");
    }

    struct open_file *of = find_file(files, cfd);
    if (!of)
    {
        return send_err(cb->sock, "12");
    }
    if (of->mode != 'R')
    {
        return send_err(cb->sock, "14");
    }
    if (nbytes == 0)
    {
        return send_tx(cb->sock, "", 0);
    }

    size_t want = (size_t)nbytes;
    off_t pos = lseek(of->os_fd, 0, SEEK_CUR);
    struct stat st;
    if (pos >= 0 && fstat(of->os_fd, &st) == 0)
    {
        if (pos >= st.st_size)
        {
            return send_tx(cb->sock, "", 0);
        }
        size_t left = (size_t)(st.st_size - pos);
        if (want > left)
        {
            want = left;
        }
    }

    char *buf = malloc(want);
    if (!buf)
    {
        return send_err(cb->sock, "00");
    }

    size_t got = 0;
    while (got < want)
    {
        ssize_t n = read(of->os_fd, buf + got, want - got);
        if (n < 0)
        {
            free(buf);
            return send_err(cb->sock, "10");
        }
        if (n == 0)
        {
            break;
        }
        got += (size_t)n;
    }

    int res = send_tx(cb->sock, buf, got);
    free(buf);
    return res;
}

int do_write(struct conn_buf *cb, struct open_file *files)
{
    char fd_s[32];
    char len_s[32];
    int flen = read_field(cb, fd_s, sizeof(fd_s));
    int llen = read_field(cb, len_s, sizeof(len_s));
    if (flen == -1 || llen == -1)
    {
        return -1;
    }

    int cfd, nbytes;
    int fd_ok = (flen > 0 && parse_int(fd_s, &cfd));
    int len_ok = (llen > 0 && parse_int(len_s, &nbytes));
    if (!len_ok)
    {
        send_err(cb->sock, "01");
        return -1;
    }

    struct open_file *of = fd_ok ? find_file(files, cfd) : NULL;
    if (!fd_ok || !of || of->mode != 'W')
    {
        for (int i = 0; i < nbytes; i++)
        {
            if (next_byte(cb) < 0)
            {
                return -1;
            }
        }
        int bar = next_byte(cb);
        if (bar < 0)
        {
            return -1;
        }
        if (bar != '|' || !fd_ok)
        {
            return send_err(cb->sock, "01");
        }
        return send_err(cb->sock, of ? "13" : "12");
    }

    char *buf = NULL;
    if (nbytes > 0)
    {
        buf = malloc((size_t)nbytes);
        if (!buf)
        {
            for (int i = 0; i < nbytes; i++)
            {
                if (next_byte(cb) < 0)
                {
                    return -1;
                }
            }
            if (next_byte(cb) < 0)
            {
                return -1;
            }
            return send_err(cb->sock, "00");
        }
        for (int i = 0; i < nbytes; i++)
        {
            int c = next_byte(cb);
            if (c < 0)
            {
                free(buf);
                return -1;
            }
            buf[i] = (char)c;
        }
    }

    int bar = next_byte(cb);
    if (bar < 0)
    {
        free(buf);
        return -1;
    }
    if (bar != '|')
    {
        free(buf);
        return send_err(cb->sock, "01");
    }

    if (nbytes > 0 && send_all(of->os_fd, buf, (size_t)nbytes) < 0)
    {
        free(buf);
        return send_err(cb->sock, "10");
    }

    free(buf);
    return send_all(cb->sock, "OK|", 3);
}

void *handle_client(void *arg)
{
    int sock = *(int *)arg;
    free(arg);

    struct conn_buf cb;
    cb.sock = sock;
    cb.pos = 0;
    cb.end = 0;

    struct open_file *files = NULL;
    char cmd[16];

    while (1)
    {
        int clen = read_field(&cb, cmd, sizeof(cmd));
        if (clen == -1)
        {
            break;
        }

        int rc;
        if (clen == -2)
        {
            rc = send_err(sock, "01");
        }
        else if (strcmp(cmd, "LI") == 0)
        {
            rc = do_list(sock);
        }
        else if (strcmp(cmd, "OP") == 0)
        {
            rc = do_open(&cb, &files);
        }
        else if (strcmp(cmd, "CL") == 0)
        {
            rc = do_close(&cb, &files);
        }
        else if (strcmp(cmd, "RE") == 0)
        {
            rc = do_read(&cb, files);
        }
        else if (strcmp(cmd, "WR") == 0)
        {
            rc = do_write(&cb, files);
        }
        else
        {
            rc = send_err(sock, "01");
        }

        if (rc < 0)
        {
            break;
        }
    }

    pthread_mutex_lock(&lock_mtx);
    while (files)
    {
        struct open_file *next = files->next;
        close(files->os_fd);
        release_lock(files->name, files->mode);
        free(files);
        files = next;
    }
    pthread_mutex_unlock(&lock_mtx);

    close(sock);
    return NULL;
}

int main(int argc, char *argv[])
{
    if (argc != 3)
    {
        fprintf(stderr, "Usage: %s <port> <directory>\n", argv[0]);
        return 1;
    }

    int port;
    if (!parse_int(argv[1], &port) || port < 1 || port > 65535)
    {
        fprintf(stderr, "Invalid port: %s\n", argv[1]);
        return 1;
    }

    root_dir = argv[2];
    struct stat st;
    if (stat(root_dir, &st) < 0 || !S_ISDIR(st.st_mode))
    {
        fprintf(stderr, "Invalid directory: %s\n", root_dir);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
    {
        perror("socket");
        return 1;
    }

    int reuse = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 16) < 0)
    {
        perror("listen");
        close(server_fd);
        return 1;
    }

    while (1)
    {
        int client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0)
        {
            perror("accept");
            continue;
        }

        int *p = malloc(sizeof(int));
        if (!p)
        {
            close(client_fd);
            continue;
        }
        *p = client_fd;

        pthread_t tid;
        if (pthread_create(&tid, NULL, handle_client, p) != 0)
        {
            perror("pthread_create");
            free(p);
            close(client_fd);
            continue;
        }
        pthread_detach(tid);
    }

    close(server_fd);
    return 0;
}
