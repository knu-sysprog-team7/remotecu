#pragma once
#include <stdint.h>
struct in_addr { uint32_t s_addr; };
struct sockaddr_in { unsigned short sin_family, sin_port; struct in_addr sin_addr; char pad[8]; };
#define IPPROTO_TCP 6
#define INADDR_ANY 0
uint32_t htonl(uint32_t);
unsigned short htons(unsigned short);
