/* SPDX-License-Identifier: MIT
 *
 * wire.h — the fixed-size framing + SCM_RIGHTS primitives shared by the helper
 * (helper/drmtap-helper.c), the library-side client (src/privilege_helper.c),
 * and the wire-protocol tests (tests/test_wire.c). Keeping one implementation
 * here means the tests exercise the SAME code the helper IPC runs, and the two
 * ends cannot drift apart.
 *
 * Contract:
 *   - wire_recv_all / wire_send_all: transfer exactly `len` bytes, retrying on
 *     partial transfers and EINTR; return 0 on success, -1 on EOF/error. A
 *     truncated fixed-size frame is thus rejected, never acted on partially.
 *   - wire_send_fd: attach one fd via SCM_RIGHTS to `meta`, finishing any
 *     partial metadata write so the receiver is never left waiting.
 *   - wire_recv_fd: receive `meta` + at most one fd, set close-on-exec on the
 *     fd ATOMICALLY (MSG_CMSG_CLOEXEC), and reject a truncated control message
 *     (MSG_CTRUNC) so a dropped/extra descriptor cannot slip through.
 */
#ifndef DRMTAP_WIRE_H
#define DRMTAP_WIRE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>

/* ---- Command framing (library -> helper) --------------------------------
 * A command frame carries a magic + protocol version so a helper and a library
 * built from different releases fail cleanly instead of misreading each other:
 * the helper rejects any frame whose magic/version/length do not match its own
 * build and stops serving, rather than acting on a misparsed frame. The channel
 * is a host-local socketpair between two ends of the same machine, so the multi
 * byte fields are native byte order (both ends share the host endianness); there
 * is no cross-machine transport to byte-swap for. Defined here, once, so the
 * helper, the library client and the tests cannot drift apart. */
#define HELPER_PROTO_MAGIC   0x544D5244u  /* "DRMT" as a little-endian u32 */
/* STAYS 1. Adding the hotspot provenance to the cursor reply was first done by
 * bumping this, which is wrong in a way that only showed up when it was run: the
 * version travels in every command, so an older helper then refuses CMD_GRAB
 * too, and a host with a stale drmtap-helper anywhere in the search path loses
 * ALL unprivileged capture in exchange for one bit of cursor metadata. Measured,
 * not imagined - this box had a July helper in /usr/local/bin and the capture
 * test went red. The compatible way to extend a protocol with no reply header is
 * a NEW COMMAND whose reply has the new shape (CMD_GET_CURSOR2): an old helper
 * rejects the unknown type at wire_cmd_valid and the client falls back to
 * CMD_GET_CURSOR, keeping capture and losing only the provenance. Bump this only
 * for a change that really cannot be expressed as a new command. */
#define HELPER_PROTO_VERSION 1u

/* Command types (the `type` field of a command frame). */
#define CMD_GRAB       0x01u
#define CMD_GET_CURSOR 0x02u
/* Same capture as CMD_GET_CURSOR, answered with helper_cursor_wire2_t (which
 * adds the hotspot provenance). A helper that does not know this type closes the
 * connection without replying, which is the client's signal to fall back. */
#define CMD_GET_CURSOR2 0x03u
/* Every lit layer of the CRTC (multi-plane scanout, 0.6.0), answered with
 * helper_layers_reply_t carrying the fds, then `packet_len` bytes of a libdrmtap
 * packet (src/layers.h). Added as a NEW command for the reason given at
 * HELPER_PROTO_VERSION: an older helper rejects it at wire_cmd_valid and closes
 * the connection, and the client falls back to CMD_GRAB (primary plane only). */
#define CMD_GRAB_LAYERS  0x04u
/* Same reply framing as CMD_GRAB_LAYERS, except the packet may carry the
 * DRMTAP_PKT_FLAG_GAMMA_LUT trailer (0.6.2+) when the CRTC applies a non-identity
 * GAMMA_LUT on a PQ HDR scanout. Kept distinct from CMD_GRAB_LAYERS so a newer
 * helper talking to an older library never emits a packet flag that library
 * rejects; a newer library talking to an older helper falls back to
 * CMD_GRAB_LAYERS (losing only the LUT). */
#define CMD_GRAB_LAYERS2 0x05u
#define CMD_QUIT       0xFFu

typedef struct {
    uint32_t magic;    /* HELPER_PROTO_MAGIC */
    uint16_t version;  /* HELPER_PROTO_VERSION */
    uint16_t type;     /* CMD_GRAB / CMD_GET_CURSOR / CMD_QUIT */
    uint32_t length;   /* total frame length in bytes (== sizeof(helper_cmd_grab_t)) */
    uint32_t crtc_id;  /* target CRTC id (0 = auto-select first active) */
} helper_cmd_grab_t;   /* 16 bytes, naturally aligned, no padding */

/* Build a command frame with the header fields set for this build. */
static inline helper_cmd_grab_t wire_cmd(uint16_t type, uint32_t crtc_id) {
    helper_cmd_grab_t c;
    memset(&c, 0, sizeof(c));
    c.magic = HELPER_PROTO_MAGIC;
    c.version = HELPER_PROTO_VERSION;
    c.type = type;
    c.length = (uint32_t)sizeof(helper_cmd_grab_t);
    c.crtc_id = crtc_id;
    return c;
}

/* True only for a valid, version-matched command frame carrying a known command
 * type. A foreign magic, a different protocol version, a length that does not
 * match this build's frame, or a type outside the declared CMD_* set all fail
 * here, so a stale helper/library binary or a malformed command is rejected at
 * one gate before dispatch, not misparsed. */
static inline int wire_cmd_valid(const helper_cmd_grab_t *c) {
    return c->magic == HELPER_PROTO_MAGIC &&
           c->version == HELPER_PROTO_VERSION &&
           c->length == (uint32_t)sizeof(helper_cmd_grab_t) &&
           (c->type == CMD_GRAB || c->type == CMD_GET_CURSOR ||
            c->type == CMD_GET_CURSOR2 || c->type == CMD_GRAB_LAYERS ||
            c->type == CMD_GRAB_LAYERS2 || c->type == CMD_QUIT);
}

/* Most fds one message may carry (CMD_GRAB_LAYERS: up to 4 layers of up to 4
 * buffer objects each). */
#define WIRE_MAX_FDS 16

/* The CMD_GRAB_LAYERS reply header. status 0 = a packet of packet_len bytes
 * follows and nfds fds came with this header; anything else = no packet, no fds. */
typedef struct {
    uint32_t status;
    uint32_t packet_len;
    uint32_t nfds;
    uint32_t reserved;
} helper_layers_reply_t;
_Static_assert(sizeof(helper_layers_reply_t) == 16,
               "the CMD_GRAB_LAYERS reply layout is frozen: extend via a new command");

/* Send exactly len bytes, handling partial writes and EINTR. 0 ok, -1 error. */
static inline int wire_send_all(int sock, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            return -1; /* peer gone */
        }
        sent += (size_t)n;
    }
    return 0;
}

/* Receive exactly len bytes, handling partial reads and EINTR. Returns 0 on a
 * complete read, -1 on EOF/error/partial — so a truncated command frame is
 * rejected rather than acted on with uninitialized fields. */
static inline int wire_recv_all(int sock, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(sock, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            return -1; /* peer closed (clean at a boundary, or mid-frame) */
        }
        got += (size_t)n;
    }
    return 0;
}

/* Send one fd via SCM_RIGHTS together with meta bytes. sendmsg attaches the fd
 * to the first byte but may write fewer than meta_len metadata bytes; finish
 * the remainder so the receiver is not left waiting on a partial frame while we
 * report success. Returns 0 on success, -1 on error. */
static inline int wire_send_fd(int sock, int fd, const void *meta, size_t meta_len) {
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } cmsg_buf;
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = (void *)meta;
    iov.iov_len = meta_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));

    ssize_t n;
    do {
        n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return -1;
    }
    if ((size_t)n < meta_len) {
        return wire_send_all(sock, (const unsigned char *)meta + (size_t)n,
                             meta_len - (size_t)n);
    }
    return 0;
}

/* Receive meta bytes + at most one fd via SCM_RIGHTS. MSG_CMSG_CLOEXEC sets
 * FD_CLOEXEC atomically on any received fd (a plain recvmsg + fcntl would race
 * in a multithreaded process). A truncated control message (MSG_CTRUNC) — an
 * undersized ancillary buffer or an unexpected extra descriptor — is rejected
 * so a possibly-mismatched fd/metadata pair is never used. *out_fd is -1 when
 * no fd was received. Returns 0 on success, -1 on EOF/error. */
static inline int wire_recv_fd(int sock, void *meta_buf, size_t meta_len, int *out_fd) {
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } cmsg_buf;
    *out_fd = -1;
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = meta_buf;
    iov.iov_len = meta_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    ssize_t n;
    do {
        n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }

    /* Collect every descriptor the kernel installed across all SCM_RIGHTS
     * blocks. At most one fd is expected; zero is legitimate (a metadata-only
     * message, e.g. the V2 pixel path that passes no DMA-BUF), but two or more —
     * or any truncation — is a protocol violation. Every received descriptor
     * beyond the first is closed immediately, and on a reject the first is
     * closed too, so no path leaks a descriptor. This matters because on LP64
     * CMSG_SPACE is identical for one and two ints, so a peer can slip TWO fds
     * into the one-fd control buffer with NO MSG_CTRUNC, and the truncated path
     * can still install the fds that fit before the kernel raised MSG_CTRUNC. */
    int accepted = -1;
    int nfds = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) {
            continue;
        }
        size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; i++) {
            int fd;
            memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
            if (nfds == 0) {
                accepted = fd; /* keep the first; may still be rejected below */
            } else {
                close(fd);     /* never keep an unexpected extra descriptor */
            }
            nfds++;
        }
    }
    if ((msg.msg_flags & MSG_CTRUNC) || nfds > 1) {
        if (accepted >= 0) {
            close(accepted);
        }
        return -1;
    }
    /* nfds is 0 (accepted stays -1) or 1 (accepted holds the single fd). */
    *out_fd = accepted;

    /* A short first read is possible; read the metadata remainder. */
    if ((size_t)n < meta_len) {
        if (wire_recv_all(sock, (unsigned char *)meta_buf + n, meta_len - (size_t)n) < 0) {
            close(*out_fd);
            *out_fd = -1;
            return -1;
        }
    }
    return 0;
}

/* Send `meta` with n (0..WIRE_MAX_FDS) fds attached via SCM_RIGHTS, finishing a
 * partial metadata write like wire_send_fd. n == 0 sends the bytes alone (an
 * empty SCM_RIGHTS block is invalid). Returns 0 on success, -1 on error. */
static inline int wire_send_fds(int sock, const int *fds, size_t n,
                                const void *meta, size_t meta_len) {
    if (n == 0) {
        return wire_send_all(sock, meta, meta_len);
    }
    if (n > WIRE_MAX_FDS || !fds) {
        return -1;
    }
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int) * WIRE_MAX_FDS)];
    } cmsg_buf;
    memset(&msg, 0, sizeof(msg));
    memset(&cmsg_buf, 0, sizeof(cmsg_buf));
    iov.iov_base = (void *)meta;
    iov.iov_len = meta_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * n);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * n);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * n);
    ssize_t r;
    do {
        r = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        return -1;
    }
    if ((size_t)r < meta_len) {
        return wire_send_all(sock, (const unsigned char *)meta + (size_t)r,
                             meta_len - (size_t)r);
    }
    return 0;
}

/* Receive `meta` plus at most `max_fds` (<= WIRE_MAX_FDS) fds. Same rules as
 * wire_recv_fd: MSG_CMSG_CLOEXEC, and a truncated control message or more fds
 * than allowed rejects the whole message with every received fd closed.
 * *n_out is the number of fds stored in fds[]. Returns 0 or -1. */
static inline int wire_recv_fds(int sock, void *meta_buf, size_t meta_len,
                                int *fds, size_t max_fds, size_t *n_out) {
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        /* One spare slot so "one more than allowed" arrives (and is refused)
         * instead of being cut by MSG_CTRUNC with no way to count it. */
        char buf[CMSG_SPACE(sizeof(int) * (WIRE_MAX_FDS + 1))];
    } cmsg_buf;
    *n_out = 0;
    if (max_fds > WIRE_MAX_FDS) {
        max_fds = WIRE_MAX_FDS;
    }
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = meta_buf;
    iov.iov_len = meta_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    ssize_t r;
    do {
        r = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (r < 0 && errno == EINTR);
    if (r <= 0) {
        return -1;
    }
    size_t kept = 0;
    int bad = (msg.msg_flags & MSG_CTRUNC) != 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0)) {
            continue;
        }
        size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; i++) {
            int fd;
            memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
            if (kept < max_fds) {
                fds[kept++] = fd;
            } else {
                close(fd);
                bad = 1;
            }
        }
    }
    if (bad) {
        for (size_t i = 0; i < kept; i++) {
            close(fds[i]);
        }
        return -1;
    }
    if ((size_t)r < meta_len) {
        if (wire_recv_all(sock, (unsigned char *)meta_buf + r, meta_len - (size_t)r) < 0) {
            for (size_t i = 0; i < kept; i++) {
                close(fds[i]);
            }
            return -1;
        }
    }
    *n_out = kept;
    return 0;
}

/* ---- Cursor reply (helper -> library) -----------------------------------
 * Fixed-size metadata, followed by `data_size` bytes of ARGB8888 pixels when
 * `visible` and `data_size` are non-zero. Defined HERE, once, and used by both
 * ends: it used to be declared twice (drmtap_internal.h and the helper's own
 * `struct cursor_metadata`) with a comment asking the two to be kept identical,
 * which is a drift waiting to happen the moment a field is added — and adding
 * one is exactly what `hot_from_property` did. There is no header on this reply,
 * so its layout is pinned by HELPER_PROTO_VERSION alone. */
typedef struct {
    int32_t  x, y;          /* cursor plane CRTC_X/CRTC_Y (top-left on screen) */
    int32_t  hot_x, hot_y;  /* hotspot offset within the cursor image */
    uint32_t width, height; /* cursor image size */
    uint32_t visible;       /* 1 = a hardware cursor plane is active on the CRTC */
    uint32_t data_size;     /* width*height*4 if visible, else 0 */
} helper_cursor_wire_t;

/* The CMD_GET_CURSOR2 reply: the frozen layout above, plus the one thing an
 * unprivileged client cannot work out for itself. Embedding rather than copying
 * keeps the common part impossible to drift. */
typedef struct {
    helper_cursor_wire_t base;
    /* 1 = `base.hot_x`/`hot_y` were read from the plane's HOTSPOT_X *and*
     * HOTSPOT_Y properties; 0 = at least one was absent, so those zeros are a
     * lack of information and not a hotspot at the image's top-left corner. */
    uint32_t hot_from_property;
} helper_cursor_wire2_t;

/* The one rule that decides `hot_from_property`, shared by both ends so the
 * direct read and the helper's read cannot answer differently for the same
 * plane. A pair is a hotspot only when it is COMPLETE: a plane exposing just one
 * of HOTSPOT_X/HOTSPOT_Y would otherwise contribute one real coordinate and one
 * invented zero, which is worse than declaring the hotspot unknown, because the
 * error is silent and only on one axis. No driver known to us does this; the
 * rule is written down because the alternative reading (either property is
 * enough) is the one a reader would otherwise assume. */
static inline int wire_hot_measured(int have_hot_x, int have_hot_y) {
    return (have_hot_x && have_hot_y) ? 1 : 0;
}

/* All 4-byte fields, so there is no padding to disagree about between the two
 * builds; pinned so a field added without a version bump fails the build here
 * instead of desynchronizing a live stream. */
_Static_assert(sizeof(helper_cursor_wire_t) == 32,
               "the CMD_GET_CURSOR reply layout is frozen: extend via a new command");
_Static_assert(sizeof(helper_cursor_wire2_t) == 36,
               "the CMD_GET_CURSOR2 reply layout changed: add another command");

/* The helper's backoff after a failed CMD_GRAB_LAYERS is per CRTC: a CRTC that
 * cannot export its layers (a bad id, more lit planes than a packet carries) must
 * not stop the others, a second monitor included. A fixed table, no allocation; a
 * new CRTC takes its own slot, else a free or expired one, else the one that ends
 * first (a peer cycling through bad ids only makes the helper read planes again,
 * which hands out no fd on failure). */
#define WIRE_BACKOFF_SLOTS 8
typedef struct {
    uint32_t crtc_id;
    uint64_t until_ms;   /* 0 = free */
} wire_backoff_t;

static inline int wire_backoff_active(const wire_backoff_t *t, uint32_t crtc_id,
                                      uint64_t now_ms) {
    for (int i = 0; i < WIRE_BACKOFF_SLOTS; i++) {
        if (t[i].until_ms > now_ms && t[i].crtc_id == crtc_id) {
            return 1;
        }
    }
    return 0;
}

static inline void wire_backoff_set(wire_backoff_t *t, uint32_t crtc_id, uint64_t now_ms,
                                    uint64_t until_ms) {
    int pick = -1;
    for (int i = 0; i < WIRE_BACKOFF_SLOTS && pick < 0; i++) {
        if (t[i].until_ms && t[i].crtc_id == crtc_id) {
            pick = i;
        }
    }
    for (int i = 0; i < WIRE_BACKOFF_SLOTS && pick < 0; i++) {
        if (t[i].until_ms <= now_ms) {
            pick = i;
        }
    }
    if (pick < 0) {
        pick = 0;
        for (int i = 1; i < WIRE_BACKOFF_SLOTS; i++) {
            if (t[i].until_ms < t[pick].until_ms) {
                pick = i;
            }
        }
    }
    t[pick].crtc_id = crtc_id;
    t[pick].until_ms = until_ms;
}

#endif /* DRMTAP_WIRE_H */
