#ifndef FS_ACCEPTQ_H
#define FS_ACCEPTQ_H
#include <stdbool.h>
#include <sys/socket.h>

struct fd;
struct acceptq;

// See acceptq.c. After a successful listen() of a TCP socket: accept its
// connections into a queue as long as the backlog.
void acceptq_listen(struct fd *sock, int backlog);
// Whether accept() would find a connection
bool acceptq_ready(struct fd *sock);
// The host fd of the next connection, or an error (_EAGAIN, _EINTR)
int acceptq_take(struct fd *sock, bool nonblock, struct sockaddr_storage *addr, socklen_t *addr_len);
// From the socket's close
void acceptq_close(struct fd *sock);

#endif
