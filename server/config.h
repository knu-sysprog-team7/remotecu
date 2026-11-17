#ifndef RC_SERVER_CONFIG_H
#define RC_SERVER_CONFIG_H

#include <stdint.h>

/* Override with -D at build time. Limits apply to each session. */
#ifndef RC_MAX_PAYLOAD
#define RC_MAX_PAYLOAD (64ULL << 20)
#endif
#ifndef RC_MAX_RESPONSE
#define RC_MAX_RESPONSE (64ULL << 20)
#endif
#ifndef RC_MEMORY_QUOTA
#define RC_MEMORY_QUOTA (256ULL << 20)
#endif
#ifndef RC_MAX_ALLOCS
#define RC_MAX_ALLOCS 4096
#endif
#ifndef RC_MAX_MODULES
#define RC_MAX_MODULES 64
#endif
#define RC_MAX_CLIENTS 16
#define RC_MAX_NAME 1024
#define RC_MAX_ARG_BYTES 32768
#define RC_IO_TIMEOUT_SEC 60
#define RC_LISTEN_BACKLOG 16

#endif
