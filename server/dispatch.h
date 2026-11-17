#ifndef RC_DISPATCH_H
#define RC_DISPATCH_H

#include "session.h"

int rc_validate_header(const rc_req_hdr *h);
int rc_validate_request(const rc_session *s, const rc_req_hdr *h, const void *payload);
int rc_reply(int fd, int status, const void *data, size_t size);
/* 1 = keep connection; 0 = close, including BYE (which has no reply). */
int rc_dispatch(rc_session *s, const rc_req_hdr *h, const void *payload);

#endif
