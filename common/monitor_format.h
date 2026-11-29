#ifndef RC_MONITOR_FORMAT_H
#define RC_MONITOR_FORMAT_H

#include "../protocol.h"

#define RC_DEFAULT_SERVER_LOG "rcuda-server.log"

static inline const char *rc_operation_name(uint32_t op)
{
    switch (op) {
    case OP_HELLO: return "HELLO";
    case OP_REGISTER_FATBIN: return "REGISTER_FATBIN";
    case OP_REGISTER_FUNC: return "REGISTER_FUNC";
    case OP_MALLOC: return "MALLOC";
    case OP_MEMCPY_H2D: return "H2D";
    case OP_LAUNCH: return "LAUNCH";
    case OP_MEMCPY_D2H: return "D2H";
    case OP_FREE: return "FREE";
    case OP_BYE: return "BYE";
    case OP_MEMCPY_D2D: return "D2D";
    case OP_MEMSET: return "MEMSET";
    case OP_SYNC: return "SYNC";
    default: return "-";
    }
}

#endif
