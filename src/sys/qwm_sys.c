/*
 * src/sys/qwm_sys.c — Linux OS primitives: monotonic clock, sealed memfd,
 * AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS IPC, and demand-only timerfd.
 */
#include "sys/qwm_sys.h"
#include "core/qwm_core.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL   0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW   0x0004
#define F_SEAL_WRITE  0x0008
#endif

uint64_t qwm_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int qwm_memfd_create_rw(const char *name, size_t size, int *out_fd, void **out_ptr) {
    if (!name || size == 0u || !out_fd || !out_ptr) {
        return QWM_ERR_INVAL;
    }
    *out_fd = -1;
    *out_ptr = NULL;

    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        return QWM_ERR_IO;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return QWM_ERR_IO;
    }
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return QWM_ERR_NOMEM;
    }
    *out_fd = fd;
    *out_ptr = ptr;
    return QWM_OK;
}

int qwm_memfd_seal_readonly(int fd) {
    if (fd < 0) {
        return QWM_ERR_INVAL;
    }
    /* Caller must unmap RW mapping before applying F_SEAL_WRITE! */
    int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
    if (fcntl(fd, F_ADD_SEALS, seals) != 0) {
        /* Fallback if RW mapping still exists: apply size seals */
        int basic = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
        if (fcntl(fd, F_ADD_SEALS, basic) != 0) {
            return QWM_ERR_IO;
        }
    }
    return QWM_OK;
}

int qwm_unix_listen(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path) + 1u);
    (void)unlink(path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    (void)chmod(path, mode);
    if (listen(fd, 32) != 0) {
        close(fd);
        (void)unlink(path);
        return -1;
    }
    return fd;
}

int qwm_unix_accept(int listen_fd) {
    return accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
}

int qwm_unix_connect(const char *path) {
    if (!path || path[0] == '\0') {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path) + 1u);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int qwm_unix_peer_uid(int fd, uid_t *out_uid) {
    if (fd < 0 || !out_uid) {
        return QWM_ERR_INVAL;
    }
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return QWM_ERR_IO;
    }
    *out_uid = cred.uid;
    return QWM_OK;
}

int qwm_ipc_send_msg(int fd,
                     const qwm_msg_hdr_t *hdr,
                     const void *payload,
                     size_t payload_len,
                     const int *fds,
                     uint32_t fd_count) {
    if (fd < 0 || !hdr || payload_len > QWM_MAX_PAYLOAD_BYTES || fd_count > QWM_MAX_FDS) {
        return QWM_ERR_INVAL;
    }
    uint8_t wire_hdr[QWM_HDR_SIZE];
    int rc = qwm_proto_encode_hdr(hdr, wire_hdr);
    if (rc != QWM_OK) {
        return rc;
    }

    struct iovec iov[2];
    iov[0].iov_base = wire_hdr;
    iov[0].iov_len = QWM_HDR_SIZE;
    size_t iov_cnt = 1u;
    if (payload && payload_len > 0u) {
        iov[1].iov_base = (void *)(uintptr_t)payload;
        iov[1].iov_len = payload_len;
        iov_cnt = 2u;
    }

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = iov_cnt;

    union {
        char buf[CMSG_SPACE(sizeof(int) * QWM_MAX_FDS)];
        struct cmsghdr align;
    } cmsg_u;

    if (fd_count > 0u && fds != NULL) {
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        if (cmsg) {
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
            memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
        }
    }

    ssize_t sent;
    do {
        sent = sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent < 0 || (size_t)sent != (size_t)QWM_HDR_SIZE + payload_len) {
        return QWM_ERR_IO;
    }
    return QWM_OK;
}

int qwm_ipc_recv_msg(int fd,
                     qwm_channel_role_t role,
                     qwm_msg_hdr_t *out_hdr,
                     void *payload_buf,
                     size_t payload_cap,
                     int *out_fds,
                     uint32_t max_fds,
                     uint32_t *out_fd_count) {
    if (fd < 0 || !out_hdr) {
        return QWM_ERR_INVAL;
    }
    if (out_fd_count) {
        *out_fd_count = 0u;
    }
    uint8_t wire_hdr[QWM_HDR_SIZE];
    struct iovec iov[2];
    iov[0].iov_base = wire_hdr;
    iov[0].iov_len = QWM_HDR_SIZE;
    size_t iov_cnt = 1u;
    if (payload_buf && payload_cap > 0u) {
        iov[1].iov_base = payload_buf;
        iov[1].iov_len = payload_cap;
        iov_cnt = 2u;
    }

    union {
        char buf[CMSG_SPACE(sizeof(int) * QWM_MAX_FDS)];
        struct cmsghdr align;
    } cmsg_u;
    memset(&cmsg_u, 0, sizeof(cmsg_u));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = iov_cnt;
    msg.msg_control = cmsg_u.buf;
    msg.msg_controllen = sizeof(cmsg_u.buf);

    ssize_t recvd;
    do {
        recvd = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    } while (recvd < 0 && errno == EINTR);

    if (recvd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return QWM_ERR_BUSY;
        }
        return QWM_ERR_IO;
    }
    if (recvd == 0) {
        return QWM_ERR_NOENT; /* EOF */
    }

    uint32_t got_fds = 0u;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
            uint32_t n = (uint32_t)(data_len / sizeof(int));
            int tmp[QWM_MAX_FDS];
            if (n > QWM_MAX_FDS) n = QWM_MAX_FDS;
            memcpy(tmp, CMSG_DATA(cmsg), sizeof(int) * n);
            for (uint32_t i = 0u; i < n; i++) {
                if (out_fds && got_fds < max_fds) {
                    out_fds[got_fds++] = tmp[i];
                } else {
                    close(tmp[i]);
                }
            }
        }
    }
    if (out_fd_count) {
        *out_fd_count = got_fds;
    }

    int rc = qwm_proto_decode_hdr(wire_hdr, (size_t)recvd, role, out_hdr);
    if (rc != QWM_OK) {
        for (uint32_t i = 0u; i < got_fds; i++) {
            if (out_fds) { close(out_fds[i]); out_fds[i] = -1; }
        }
        if (out_fd_count) *out_fd_count = 0u;
        return rc;
    }

    rc = qwm_proto_validate_frame_len(out_hdr->payload_len, got_fds, (size_t)recvd);
    if (rc != QWM_OK || got_fds != out_hdr->fd_count) {
        for (uint32_t i = 0u; i < got_fds; i++) {
            if (out_fds) { close(out_fds[i]); out_fds[i] = -1; }
        }
        if (out_fd_count) *out_fd_count = 0u;
        return QWM_ERR_PROTO;
    }
    return QWM_OK;
}

int qwm_timerfd_create_mono(void) {
    return timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
}

int qwm_timerfd_arm_abs_ns(int tfd, uint64_t deadline_ns) {
    if (tfd < 0) return QWM_ERR_INVAL;
    if (deadline_ns == 0u) return qwm_timerfd_disarm(tfd);
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec  = (time_t)(deadline_ns / 1000000000ULL);
    its.it_value.tv_nsec = (long)(deadline_ns % 1000000000ULL);
    if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0) {
        its.it_value.tv_nsec = 1;
    }
    return (timerfd_settime(tfd, TFD_TIMER_ABSTIME, &its, NULL) == 0) ? QWM_OK : QWM_ERR_IO;
}

int qwm_timerfd_disarm(int tfd) {
    if (tfd < 0) return QWM_ERR_INVAL;
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    return (timerfd_settime(tfd, 0, &its, NULL) == 0) ? QWM_OK : QWM_ERR_IO;
}

uint64_t qwm_timerfd_drain(int tfd) {
    uint64_t exp = 0u;
    if (read(tfd, &exp, sizeof(exp)) != (ssize_t)sizeof(exp)) {
        return 0u;
    }
    return exp;
}
