CC = gcc
CFLAGS = -Wall -Wextra -g -pthread

all: nfsd

nfsd: nfsd.c
	$(CC) $(CFLAGS) -o nfsd nfsd.c

test_nfsd: test_nfsd.c
	$(CC) -Wall -Wextra -g -o test_nfsd test_nfsd.c

clean:
	rm -f nfsd test_nfsd
