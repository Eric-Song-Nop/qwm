#ifndef QWM_SYS_H
#define QWM_SYS_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"

uint64_t qwm_now_ns(void);

int qwm_memfd_create_rw(const char *name, size_t size, int *out_fd, void **out_ptr);
int qwm_memfd_seal_readonly(int fd);

int qwm_unix_listen(const char *path, mode_t mode);
int qwm_unix_accept(int listen_fd);
int qwm_unix_connect(const char *path);
int qwm_unix_peer_uid(int fd, uid_t *out_uid);

int qwm_ipc_send_msg(int fd,
                     const qwm_msg_hdr_t *hdr,
                     const void *payload,
                     size_t payload_len,
                     const int *fds,
                     uint32_t fd_count);

int qwm_ipc_recv_msg(int fd,
                     qwm_channel_role_t role,
                     qwm_msg_hdr_t *out_hdr,
                     void *payload_buf,
                     size_t payload_cap,
                     int *out_fds,
                     uint32_t max_fds,
                     uint32_t *out_fd_count);

int qwm_timerfd_create_mono(void);
int qwm_timerfd_arm_abs_ns(int tfd, uint64_t deadline_ns);
int qwm_timerfd_disarm(int tfd);
uint64_t qwm_timerfd_drain(int tfd);

#endif /* QWM_SYS_H */
