#ifndef RC_CLIENT_METRICS_H
#define RC_CLIENT_METRICS_H
#include <stddef.h>
#include "../common/monitor.h"
int rc_metric_enabled(void);
void rc_metric_server(const char *host, const char *port);
void rc_metric_connection(const char *state);
void rc_metric_start(uint32_t op);
void rc_metric_end(const rc_monitor_rec *r, size_t sent_bytes, size_t received_bytes,
                   size_t copy_bytes);
#endif
