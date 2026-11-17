#pragma once
#include <sys/types.h>
#include <stddef.h>
typedef unsigned int socklen_t;
struct sockaddr { unsigned short sa_family; char sa_data[14]; };
#define MSG_NOSIGNAL 0
#define AF_INET 2
#define SOCK_STREAM 1
#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_RCVTIMEO 3
#define SO_SNDTIMEO 4
#define SHUT_RDWR 2
ssize_t send(int, const void *, size_t, int);
ssize_t recv(int, void *, size_t, int);
int socket(int, int, int);
int setsockopt(int, int, int, const void *, socklen_t);
int bind(int, const struct sockaddr *, socklen_t);
int listen(int, int);
int accept(int, struct sockaddr *, socklen_t *);
int shutdown(int, int);
