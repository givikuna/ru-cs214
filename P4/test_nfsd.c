#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

static void expect_li_contains(int fd, const char *needle)
{
    send_str(fd, "LI|");
    Reply li = recv_reply(fd);
    assert(strcmp(li.code, "TX") == 0);
    assert(strstr(li.body, needle) != NULL);
    free(li.body);
}

static void expect_li_omits(int fd, const char *needle)
{
    send_str(fd, "LI|");
    Reply li = recv_reply(fd);
    assert(strcmp(li.code, "TX") == 0);
    assert(strstr(li.body, needle) == NULL);
    free(li.body);
}

static void expect_disconnect(int fd)
{
    char c;
    ssize_t n = read(fd, &c, 1);
    assert(n == 0);
}

static void test_basic_ops(int port)
{
    int c1 = connect_server(port);

    send_str(c1, "OP|W|1|hello.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|0||");
    expect_ok(c1);
    send_str(c1, "WR|1|11|hello world|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    expect_li_contains(c1, "- hello.txt\n");

    send_str(c1, "OP|R|01|hello.txt|");
    expect_ok(c1);
    send_str(c1, "RE|1|0|");
    expect_tx(c1, "", 0);
    send_str(c1, "RE|1|5|");
    expect_tx(c1, "hello", 5);
    send_str(c1, "RE|1|100|");
    expect_tx(c1, " world", 6);
    send_str(c1, "RE|1|10|");
    expect_tx(c1, "", 0);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    close(c1);
    printf("[PASS] Basic OP, WR, RE, EOF, 0-byte I/O, CL, LI '-', and leading zeros\n");
}

static void test_write_truncation(int port)
{
    int c1 = connect_server(port);

    send_str(c1, "OP|W|1|trunc.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|11|hello world|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|W|1|trunc.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|2|hi|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|R|1|trunc.txt|");
    expect_ok(c1);
    send_str(c1, "RE|1|100|");
    expect_tx(c1, "hi", 2);
    send_str(c1, "RE|1|10|");
    expect_tx(c1, "", 0);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|W|1|trunc.txt|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|R|1|trunc.txt|");
    expect_ok(c1);
    send_str(c1, "RE|1|100|");
    expect_tx(c1, "", 0);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    close(c1);
    printf("[PASS] Write truncation on existing files (shorter overwrite and 0-byte truncate)\n");
}

static void test_same_client_double_read(int port)
{
    int c1 = connect_server(port);
    int c2 = connect_server(port);

    send_str(c1, "OP|W|1|dup_read.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|6|abcdef|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|R|1|dup_read.txt|");
    expect_ok(c1);
    send_str(c1, "OP|R|2|dup_read.txt|");
    expect_ok(c1);

    send_str(c1, "RE|1|2|");
    expect_tx(c1, "ab", 2);
    send_str(c1, "RE|2|4|");
    expect_tx(c1, "abcd", 4);
    send_str(c1, "RE|1|10|");
    expect_tx(c1, "cdef", 4);
    send_str(c1, "RE|1|5|");
    expect_tx(c1, "", 0);
    send_str(c1, "RE|2|10|");
    expect_tx(c1, "ef", 2);
    send_str(c1, "RE|2|5|");
    expect_tx(c1, "", 0);

    send_str(c1, "CL|1|");
    expect_ok(c1);

    expect_li_contains(c1, "r dup_read.txt\n");
    send_str(c1, "OP|W|3|dup_read.txt|");
    expect_er(c1, "13");
    send_str(c2, "OP|W|1|dup_read.txt|");
    expect_er(c2, "13");

    send_str(c1, "CL|2|");
    expect_ok(c1);

    expect_li_contains(c1, "- dup_read.txt\n");
    send_str(c2, "OP|W|1|dup_read.txt|");
    expect_ok(c2);
    send_str(c2, "CL|1|");
    expect_ok(c2);

    close(c1);
    close(c2);
    printf("[PASS] Same client opening one file twice for reading (offsets & refcount)\n");
}

static void test_concurrent_locking_and_disconnect(int port)
{
    int c1 = connect_server(port);
    int c2 = connect_server(port);

    send_str(c1, "OP|R|1|hello.txt|");
    expect_ok(c1);
    send_str(c2, "OP|R|1|hello.txt|");
    expect_ok(c2);

    send_str(c1, "RE|1|5|");
    expect_tx(c1, "hello", 5);
    send_str(c2, "RE|1|5|");
    expect_tx(c2, "hello", 5);

    send_str(c2, "OP|W|2|hello.txt|");
    expect_er(c2, "13");
    expect_li_contains(c2, "r hello.txt\n");

    send_str(c1, "CL|1|");
    expect_ok(c1);
    send_str(c2, "CL|1|");
    expect_ok(c2);
    expect_li_contains(c2, "- hello.txt\n");

    send_str(c1, "OP|W|2|hello.txt|");
    expect_ok(c1);
    send_str(c2, "OP|R|1|hello.txt|");
    expect_er(c2, "14");
    send_str(c2, "OP|W|1|hello.txt|");
    expect_er(c2, "14");
    expect_li_contains(c2, "w hello.txt\n");

    close(c1);
    usleep(100000);

    expect_li_contains(c2, "- hello.txt\n");
    send_str(c2, "OP|W|1|hello.txt|");
    expect_ok(c2);
    send_str(c2, "WR|1|11|hello world|");
    expect_ok(c2);
    send_str(c2, "CL|1|");
    expect_ok(c2);

    close(c2);
    printf("[PASS] Concurrent locking, LI statuses, and abrupt disconnect cleanup\n");
}

static void test_pipelining_and_large_payloads(int port)
{
    int c = connect_server(port);

    send_str(c, "OP|W|1|pipe.txt|WR|1|5|a|b|c|CL|1|");
    expect_ok(c);
    expect_ok(c);
    expect_ok(c);

    send_str(c, "OP|R|2|pipe.txt|RE|2|5|CL|2|");
    expect_ok(c);
    expect_tx(c, "a|b|c", 5);
    expect_ok(c);

    char big[10000];
    for (size_t i = 0; i < sizeof(big); i++)
    {
        big[i] = (char)(i & 0xFF);
    }

    send_str(c, "OP|W|3|big.txt|");
    expect_ok(c);
    send_str(c, "WR|3|10000|");
    send_all(c, big, sizeof(big));
    send_str(c, "|");
    expect_ok(c);
    send_str(c, "CL|3|");
    expect_ok(c);

    send_str(c, "OP|R|4|big.txt|RE|4|10000|CL|4|");
    expect_ok(c);
    expect_tx(c, big, sizeof(big));
    expect_ok(c);

    const char *frag = "OP|R|9|does_not_exist.txt|";
    for (size_t i = 0; frag[i] != '\0'; i++)
    {
        send_all(c, &frag[i], 1);
        usleep(5000);
    }
    expect_er(c, "11");

    close(c);
    printf("[PASS] Pipelining, embedded '|' readback, binary >4KB payloads, and fragmented sends\n");
}

static void test_all_error_codes(int port, const char *server_dir)
{
    int c1 = connect_server(port);
    int c2 = connect_server(port);

    send_str(c1, "OP|W|1|errtest.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|5|12345|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "XX|");
    expect_er(c1, "01");
    send_str(c1, "THIS_COMMAND_IS_TOO_LONG|");
    expect_er(c1, "01");

    send_str(c1, "OP|X|1|errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP|RW|1|errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP||1|errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP|R|-1|errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP|R|abc|errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP|R||errtest.txt|");
    expect_er(c1, "01");
    send_str(c1, "OP|W|1||");
    expect_er(c1, "01");
    send_str(c1, "OP|W|1|.|");
    expect_er(c1, "01");
    send_str(c1, "OP|W|1|..|");
    expect_er(c1, "01");
    send_str(c1, "OP|W|1|sub/file|");
    expect_er(c1, "01");
    send_str(c1, "OP|W|1|../escape|");
    expect_er(c1, "01");

    char overlong[550];
    memset(overlong, 'z', sizeof(overlong) - 1);
    overlong[sizeof(overlong) - 1] = '\0';
    send_str(c1, "OP|R|1|");
    send_str(c1, overlong);
    send_str(c1, "|");
    expect_er(c1, "01");

    send_str(c1, "CL||");
    expect_er(c1, "01");
    send_str(c1, "CL|abc|");
    expect_er(c1, "01");
    send_str(c1, "CL|-2|");
    expect_er(c1, "01");
    send_str(c1, "RE|abc|5|");
    expect_er(c1, "01");
    send_str(c1, "RE|1|abc|");
    expect_er(c1, "01");
    send_str(c1, "RE|1|-5|");
    expect_er(c1, "01");
    send_str(c1, "RE||5|");
    expect_er(c1, "01");

    send_str(c1, "WR|abc|3|xyz|");
    expect_er(c1, "01");
    send_str(c1, "WR|abc|3|xyzX");
    expect_er(c1, "01");

    send_str(c1, "OP|W|5|badwr.txt|");
    expect_ok(c1);
    send_str(c1, "WR|5|3|abcX");
    expect_er(c1, "01");
    send_str(c1, "CL|5|");
    expect_ok(c1);

    int c_bad = connect_server(port);
    send_str(c_bad, "OP|W|1|badlen.txt|");
    expect_ok(c_bad);
    send_str(c_bad, "WR|1|abc|");
    expect_er(c_bad, "01");
    expect_disconnect(c_bad);
    close(c_bad);
    usleep(50000);
    send_str(c1, "OP|W|5|badlen.txt|");
    expect_ok(c1);
    send_str(c1, "CL|5|");
    expect_ok(c1);

    char longname[301];
    memset(longname, 'a', 300);
    longname[300] = '\0';
    send_str(c1, "OP|R|1|");
    send_str(c1, longname);
    send_str(c1, "|");
    expect_er(c1, "10");
    send_str(c1, "OP|W|1|");
    send_str(c1, longname);
    send_str(c1, "|");
    expect_er(c1, "10");

    if (server_dir != NULL)
    {
        char subdir[1024];
        int n = snprintf(subdir, sizeof(subdir), "%s/subdir_er10", server_dir);
        assert(n > 0 && n < (int)sizeof(subdir));
        if (mkdir(subdir, 0755) == 0 || errno == EEXIST)
        {
            expect_li_omits(c1, "subdir_er10");
            send_str(c1, "OP|R|1|subdir_er10|");
            expect_er(c1, "10");
            send_str(c1, "OP|W|1|subdir_er10|");
            expect_er(c1, "10");
            rmdir(subdir);
        }
    }

    send_str(c1, "OP|R|1|no_such_file_xyz.txt|");
    expect_er(c1, "11");

    send_str(c1, "CL|99|");
    expect_er(c1, "12");
    send_str(c1, "RE|99|5|");
    expect_er(c1, "12");
    send_str(c1, "WR|99|4|data|");
    expect_er(c1, "12");
    send_str(c1, "OP|R|1|errtest.txt|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_ok(c1);
    send_str(c1, "CL|1|");
    expect_er(c1, "12");
    send_str(c1, "RE|1|5|");
    expect_er(c1, "12");
    send_str(c1, "WR|1|3|abc|");
    expect_er(c1, "12");

    send_str(c1, "OP|R|1|errtest.txt|");
    expect_ok(c1);
    send_str(c1, "WR|1|5|hello|");
    expect_er(c1, "13");
    send_str(c1, "OP|W|2|errtest.txt|");
    expect_er(c1, "13");
    send_str(c2, "OP|W|1|errtest.txt|");
    expect_er(c2, "13");

    send_str(c1, "OP|R|1|errtest.txt|");
    expect_er(c1, "15");
    send_str(c1, "OP|R|01|errtest.txt|");
    expect_er(c1, "15");
    send_str(c1, "OP|W|1|other.txt|");
    expect_er(c1, "15");

    send_str(c1, "CL|1|");
    expect_ok(c1);

    send_str(c1, "OP|W|2|errtest.txt|");
    expect_ok(c1);
    send_str(c1, "OP|W|2|other.txt|");
    expect_er(c1, "15");
    send_str(c1, "RE|2|5|");
    expect_er(c1, "14");
    send_str(c1, "OP|R|3|errtest.txt|");
    expect_er(c1, "14");
    send_str(c1, "OP|W|3|errtest.txt|");
    expect_er(c1, "14");
    send_str(c2, "OP|R|1|errtest.txt|");
    expect_er(c2, "14");
    send_str(c2, "OP|W|1|errtest.txt|");
    expect_er(c2, "14");

    send_str(c1, "CL|2|");
    expect_ok(c1);

    close(c1);
    close(c2);
    printf("[PASS] Full error code coverage (01, 10, 11, 12, 13, 14, 15) & stream resync\n");
}

static void test_multi_open_files(int port)
{
    int c = connect_server(port);

    send_str(c, "OP|W|10|multi1.txt|");
    expect_ok(c);
    send_str(c, "OP|W|20|multi2.txt|");
    expect_ok(c);

    send_str(c, "WR|10|3|AAA|");
    expect_ok(c);
    send_str(c, "WR|20|3|111|");
    expect_ok(c);
    send_str(c, "WR|10|3|BBB|");
    expect_ok(c);
    send_str(c, "WR|20|3|222|");
    expect_ok(c);

    send_str(c, "CL|10|");
    expect_ok(c);
    send_str(c, "CL|20|");
    expect_ok(c);

    send_str(c, "OP|R|10|multi1.txt|");
    expect_ok(c);
    send_str(c, "OP|R|20|multi2.txt|");
    expect_ok(c);

    send_str(c, "RE|10|3|");
    expect_tx(c, "AAA", 3);
    send_str(c, "RE|20|3|");
    expect_tx(c, "111", 3);
    send_str(c, "RE|10|3|");
    expect_tx(c, "BBB", 3);
    send_str(c, "RE|20|3|");
    expect_tx(c, "222", 3);
    send_str(c, "RE|10|3|");
    expect_tx(c, "", 0);
    send_str(c, "RE|20|3|");
    expect_tx(c, "", 0);

    send_str(c, "CL|10|");
    expect_ok(c);
    send_str(c, "CL|20|");
    expect_ok(c);

    close(c);
    printf("[PASS] Multiple concurrent open files on one client\n");
}

int main(int argc, char *argv[])
{
    int port = (argc > 1) ? atoi(argv[1]) : 15000;
    const char *server_dir = (argc > 2) ? argv[2] : NULL;

    test_basic_ops(port);
    test_write_truncation(port);
    test_same_client_double_read(port);
    test_concurrent_locking_and_disconnect(port);
    test_pipelining_and_large_payloads(port);
    test_all_error_codes(port, server_dir);
    test_multi_open_files(port);

    printf("\nAll tests passed!\n");
    return 0;
}
