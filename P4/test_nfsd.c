#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct
{
    char code[4];
    char err[8];
    char *body;
    size_t len;
} Reply;

static int connect_server(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("connect");
        exit(1);
    }
    return fd;
}

static void send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        ssize_t n = write(fd, buf + sent, len - sent);
        assert(n > 0);
        sent += (size_t)n;
    }
}

static void send_str(int fd, const char *s)
{
    send_all(fd, s, strlen(s));
}

static void read_exact(int fd, char *buf, size_t len)
{
    size_t got = 0;
    while (got < len)
    {
        ssize_t n = read(fd, buf + got, len - got);
        assert(n > 0);
        got += (size_t)n;
    }
}

static void read_field(int fd, char *out, size_t max_len)
{
    size_t i = 0;
    char c;
    while (1)
    {
        ssize_t n = read(fd, &c, 1);
        assert(n == 1);
        if (c == '|')
        {
            out[i] = '\0';
            return;
        }
        assert(i + 1 < max_len);
        out[i++] = c;
    }
}

static Reply recv_reply(int fd)
{
    Reply r;
    memset(&r, 0, sizeof(r));
    read_field(fd, r.code, sizeof(r.code));

    if (strcmp(r.code, "OK") == 0)
    {
        return r;
    }
    else if (strcmp(r.code, "ER") == 0)
    {
        read_field(fd, r.err, sizeof(r.err));
        return r;
    }
    else if (strcmp(r.code, "TX") == 0)
    {
        char len_str[32];
        read_field(fd, len_str, sizeof(len_str));
        r.len = (size_t)strtoul(len_str, NULL, 10);

        r.body = malloc(r.len + 1);
        assert(r.body != NULL);
        if (r.len > 0)
        {
            read_exact(fd, r.body, r.len);
        }
        r.body[r.len] = '\0';

        char bar;
        read_exact(fd, &bar, 1);
        assert(bar == '|');
        return r;
    }

    fprintf(stderr, "unexpected response code: %s\n", r.code);
    exit(1);
}

static void expect_ok(int fd)
{
    Reply r = recv_reply(fd);
    assert(strcmp(r.code, "OK") == 0);
}

static void expect_er(int fd, const char *code)
{
    Reply r = recv_reply(fd);
    assert(strcmp(r.code, "ER") == 0);
    if (code != NULL)
    {
        assert(strcmp(r.err, code) == 0);
    }
}

static void expect_tx(int fd, const char *expected, size_t len)
{
    Reply r = recv_reply(fd);
    assert(strcmp(r.code, "TX") == 0);
    assert(r.len == len);

    if (len > 0)
    {
        assert(memcmp(r.body, expected, len) == 0);
    }

    free(r.body);
}

int main(int argc, char *argv[])
{
    int port = (argc > 1) ? atoi(argv[1]) : 15000;

    int c1 = connect_server(port);
    send_str(c1, "OP|W|1|hello.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|11|hello world|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|R|01|hello.txt|");
    expect_ok(c1);
    send_str(c1, "RE|1|5|");
    expect_tx(c1, "hello", 5);
    send_str(c1, "RE|1|100|");
    expect_tx(c1, " world", 6);
    send_str(c1, "RE|1|10|");
    expect_tx(c1, "", 0);
    send_str(c1, "CL|1|");
    expect_ok(c1);
    printf("[PASS] Basic OP, WR, RE, EOF, CL, and leading zeros\n");

    int c2 = connect_server(port);
    send_str(c1, "OP|R|1|hello.txt|");
    expect_ok(c1);

    send_str(c2, "OP|R|1|hello.txt|");
    expect_ok(c2);

    send_str(c2, "OP|W|2|hello.txt|");
    expect_er(c2, "13");

    send_str(c2, "LI|");
    Reply li = recv_reply(c2);
    assert(strcmp(li.code, "TX") == 0);
    assert(strstr(li.body, "r hello.txt\n") != NULL);
    free(li.body);

    send_str(c1, "CL|1|");
    expect_ok(c1);
    send_str(c2, "CL|1|");
    expect_ok(c2);

    send_str(c1, "OP|W|2|hello.txt|");
    expect_ok(c1);
    send_str(c2, "OP|R|1|hello.txt|");
    expect_er(c2, "14");
    send_str(c2, "OP|W|1|hello.txt|");
    expect_er(c2, "14");

    send_str(c2, "LI|");
    li = recv_reply(c2);
    assert(strcmp(li.code, "TX") == 0);
    assert(strstr(li.body, "w hello.txt\n") != NULL);
    free(li.body);

    send_str(c1, "OP|W|2|other.txt|");
    expect_er(c1, NULL);
    printf("[PASS] Concurrent locking, LI statuses, and duplicate FD check\n");

    close(c1);
    usleep(100000);
    send_str(c2, "OP|W|1|hello.txt|");
    expect_ok(c2);
    send_str(c2, "CL|1|");
    expect_ok(c2);
    printf("[PASS] Lock release on abrupt client disconnect\n");

    send_str(c2, "OP|W|1|pipe.txt|WR|1|5|a|b|c|CL|1|");
    expect_ok(c2);
    expect_ok(c2);
    expect_ok(c2);

    char big[10000];
    memset(big, 'X', sizeof(big));

    send_str(c2, "OP|W|3|big.txt|");
    expect_ok(c2);
    send_str(c2, "WR|3|10000|");
    send_all(c2, big, sizeof(big));
    send_str(c2, "|");
    expect_ok(c2);
    send_str(c2, "CL|3|");
    expect_ok(c2);

    send_str(c2, "OP|R|4|big.txt|RE|4|10000|CL|4|");
    expect_ok(c2);
    expect_tx(c2, big, sizeof(big));
    expect_ok(c2);
    printf("[PASS] Pipelining, embedded '|' in WR, and >4KB payloads\n");

    const char *frag = "OP|R|9|does_not_exist.txt|";

    for (size_t i = 0; frag[i] != '\0'; i++)
    {
        send_all(c2, &frag[i], 1);
        usleep(5000);
    }

    expect_er(c2, "11");

    send_str(c2, "OP|W|5|badwr.txt|");
    expect_ok(c2);
    send_str(c2, "WR|5|3|abcX");
    expect_er(c2, "01");
    send_str(c2, "CL|5|");
    expect_ok(c2);
    printf("[PASS] Fragmented reads, malformed WR, and missing file errors\n");

    send_str(c2, "OP|W|10|multi1.txt|");
    expect_ok(c2);
    send_str(c2, "OP|W|20|multi2.txt|");
    expect_ok(c2);

    send_str(c2, "WR|10|3|AAA|");
    expect_ok(c2);
    send_str(c2, "WR|20|3|111|");
    expect_ok(c2);
    send_str(c2, "WR|10|3|BBB|");
    expect_ok(c2);
    send_str(c2, "WR|20|3|222|");
    expect_ok(c2);

    send_str(c2, "CL|10|");
    expect_ok(c2);
    send_str(c2, "CL|20|");
    expect_ok(c2);

    send_str(c2, "OP|R|10|multi1.txt|");
    expect_ok(c2);
    send_str(c2, "OP|R|20|multi2.txt|");
    expect_ok(c2);

    send_str(c2, "RE|10|3|");
    expect_tx(c2, "AAA", 3);
    send_str(c2, "RE|20|3|");
    expect_tx(c2, "111", 3);
    send_str(c2, "RE|10|3|");
    expect_tx(c2, "BBB", 3);
    send_str(c2, "RE|20|3|");
    expect_tx(c2, "222", 3);
    send_str(c2, "RE|10|3|");
    expect_tx(c2, "", 0);
    send_str(c2, "RE|20|3|");
    expect_tx(c2, "", 0);

    send_str(c2, "CL|10|");
    expect_ok(c2);
    send_str(c2, "CL|20|");
    expect_ok(c2);
    close(c2);
    printf("[PASS] Multiple concurrent open files on one client\n");

    printf("\nAll tests passed!\n");
    return 0;
}
