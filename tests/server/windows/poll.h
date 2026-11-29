#define POLLIN 1
struct pollfd { int fd; short events, revents; };
int poll(struct pollfd *, unsigned long, int);
