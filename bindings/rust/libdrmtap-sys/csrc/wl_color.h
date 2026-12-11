/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file wl_color.h
 * @brief Minimal, dependency-free Wayland wp_color_manager_v1 reader
 *
 * Reads each output's live SDR reference white luminance (nits) from the
 * compositor via color-management-v1 (wp_color_manager_v1 v1) over the
 * Wayland AF_UNIX socket, with no libwayland-client dependency.
 *
 * Used during HDR10 -> SDR tone-mapping so compositors that scale SDR desktop
 * content by a user brightness slider (e.g. KWin 6) normalize to the real
 * reference white instead of hardcoded 203 nits. Falls back to 0 (caller uses
 * 203 nits) whenever Wayland or wp_color_manager_v1 is unavailable, under
 * AT_SECURE, on timeout/error, or when a render-only context cannot
 * unambiguously identify the output.
 */

#ifndef DRMTAP_WL_COLOR_H
#define DRMTAP_WL_COLOR_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "drmtap_internal.h"

#define DRMTAP_WL_COLOR_MIN_WHITE    10u
#define DRMTAP_WL_COLOR_MAX_WHITE    10000u
#define DRMTAP_WL_COLOR_CONNECT_MS   50u
#define DRMTAP_WL_COLOR_REFRESH_MS   20u
#define DRMTAP_WL_COLOR_RETRY_MS     2000u
#define DRMTAP_WL_COLOR_NOPROTO_MS   10000u

/* Frozen Wayland core + color-management-v1 v1 opcodes. */
#define WL_DISPLAY_ID                    1u
#define WL_DISPLAY_REQ_SYNC              0u
#define WL_DISPLAY_REQ_GET_REGISTRY      1u
#define WL_DISPLAY_EVT_ERROR             0u

#define WL_REGISTRY_REQ_BIND             0u
#define WL_REGISTRY_EVT_GLOBAL           0u
#define WL_REGISTRY_EVT_GLOBAL_REMOVE    1u

#define WL_CALLBACK_EVT_DONE             0u

#define WL_OUTPUT_EVT_MODE               1u
#define WL_OUTPUT_EVT_NAME               4u
#define WL_OUTPUT_MODE_CURRENT           1u

#define WP_CM_REQ_GET_OUTPUT             1u
#define WP_CMO_REQ_GET_IMAGE_DESC        1u
#define WP_CMO_EVT_DESC_CHANGED          0u

#define WP_IMGDESC_REQ_DESTROY           0u
#define WP_IMGDESC_REQ_GET_INFO          1u
#define WP_IMGDESC_EVT_FAILED            0u
#define WP_IMGDESC_EVT_READY             1u

#define WP_IMGINFO_EVT_DONE              0u
#define WP_IMGINFO_EVT_LUMINANCES        6u
#define WP_IMGINFO_EVT_TARGET_LUMINANCE  8u

static inline uint64_t drmtap_wl_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static inline void drmtap_wl_color_close(drmtap_wl_color_t *st) {
    if (!st) {
        return;
    }
    if (st->connected && st->fd >= 0) {
        close(st->fd);
    }
    st->fd = -1;
    st->connected = 0;
    st->need_reconnect = 0;
    st->next_id = 0;
    st->registry_id = 0;
    st->cm_global_name = 0;
    st->cm_id = 0;
    st->sync_id = 0;
    st->sync_done = 0;
    st->outputs_truncated = 0;
    st->n_outputs = 0;
    st->rx_len = 0;
}

static inline uint32_t drmtap_wl_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline int drmtap_wl_send_all(int fd, const void *buf, size_t len,
                                     uint64_t deadline_ms) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = drmtap_wl_now_ms();
            if (now >= deadline_ms) {
                return -1;
            }
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            uint64_t diff = deadline_ms - now;
            int rem = (diff > 10000ull) ? 10000 : (int)diff;
            int pr = poll(&pfd, 1, rem);
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return 0;
}

static inline int drmtap_wl_send_msg0(int fd, uint32_t obj, uint16_t op,
                                      uint64_t deadline_ms) {
    uint32_t w[2];
    w[0] = obj;
    w[1] = (8u << 16) | (uint32_t)op;
    return drmtap_wl_send_all(fd, w, sizeof(w), deadline_ms);
}

static inline int drmtap_wl_send_msg1(int fd, uint32_t obj, uint16_t op,
                                      uint32_t a0, uint64_t deadline_ms) {
    uint32_t w[3];
    w[0] = obj;
    w[1] = (12u << 16) | (uint32_t)op;
    w[2] = a0;
    return drmtap_wl_send_all(fd, w, sizeof(w), deadline_ms);
}

static inline int drmtap_wl_send_msg2(int fd, uint32_t obj, uint16_t op,
                                      uint32_t a0, uint32_t a1,
                                      uint64_t deadline_ms) {
    uint32_t w[4];
    w[0] = obj;
    w[1] = (16u << 16) | (uint32_t)op;
    w[2] = a0;
    w[3] = a1;
    return drmtap_wl_send_all(fd, w, sizeof(w), deadline_ms);
}

static inline int drmtap_wl_send_bind(int fd, uint32_t reg_id, uint32_t name,
                                      const char *iface, uint32_t ver,
                                      uint32_t new_id, uint64_t deadline_ms) {
    size_t slen = strlen(iface) + 1u;
    size_t padded = (slen + 3u) & ~3u;
    size_t total = 24u + padded;
    if (total > 128u) {
        return -1;
    }
    uint8_t msg[128];
    memset(msg, 0, total);
    uint32_t hdr0 = reg_id;
    uint32_t hdr1 = ((uint32_t)total << 16) | WL_REGISTRY_REQ_BIND;
    uint32_t slen32 = (uint32_t)slen;
    memcpy(msg + 0, &hdr0, 4);
    memcpy(msg + 4, &hdr1, 4);
    memcpy(msg + 8, &name, 4);
    memcpy(msg + 12, &slen32, 4);
    memcpy(msg + 16, iface, slen);
    memcpy(msg + 16 + padded, &ver, 4);
    memcpy(msg + 20 + padded, &new_id, 4);
    return drmtap_wl_send_all(fd, msg, total, deadline_ms);
}

/* Parse a Wayland string at payload[*off], copying up to cap-1 bytes into out
 * (if non-NULL) and advancing *off past the 4-byte-padded field. */
static inline int drmtap_wl_parse_str(const uint8_t *payload, size_t plen,
                                      size_t *off, char *out, size_t cap) {
    if (*off + 4u > plen) {
        return -1;
    }
    uint32_t slen = drmtap_wl_u32(payload + *off);
    *off += 4u;
    if (slen > plen - *off) {
        return -1;
    }
    size_t padded = ((size_t)slen + 3u) & ~3u;
    if (padded > plen - *off) {
        return -1;
    }
    size_t copy = (slen > 0) ? (size_t)(slen - 1u) : 0u;
    if (copy >= cap) {
        copy = cap - 1u;
    }
    if (copy > 0) {
        memcpy(out, payload + *off, copy);
    }
    out[copy] = '\0';
    *off += padded;
    return 0;
}

static inline int drmtap_wl_start_desc(drmtap_wl_color_t *st,
                                       drmtap_wl_color_output_t *o,
                                       uint64_t deadline_ms) {
    if (o->cmo_id == 0 || o->desc_id != 0 || o->info_id != 0) {
        return 0;
    }
    if (st->next_id >= 0x00f00000u) {
        st->need_reconnect = 1;
        return -1;
    }
    uint32_t desc_id = st->next_id++;
    if (drmtap_wl_send_msg1(st->fd, o->cmo_id, WP_CMO_REQ_GET_IMAGE_DESC,
                            desc_id, deadline_ms) < 0) {
        return -1;
    }
    o->desc_id = desc_id;
    o->dirty = 0;
    o->pend_max_lum = 0;
    o->pend_target_max_lum = 0;
    o->pend_ref_white = 0;
    o->pend_have_lum = 0;
    return 0;
}

/* Dispatch one complete Wayland event. Returns 0 on success, -1 on protocol error. */
static inline int drmtap_wl_dispatch_msg(drmtap_wl_color_t *st,
                                         uint32_t obj, uint16_t op,
                                         const uint8_t *payload, size_t plen,
                                         int collecting_globals,
                                         uint64_t deadline_ms) {
    if (obj == WL_DISPLAY_ID) {
        if (op == WL_DISPLAY_EVT_ERROR) {
            return -1;
        }
        return 0;
    }
    if (obj == st->sync_id && op == WL_CALLBACK_EVT_DONE) {
        st->sync_done = 1;
        st->sync_id = 0;
        return 0;
    }
    if (obj == st->registry_id) {
        if (op == WL_REGISTRY_EVT_GLOBAL) {
            if (plen < 12u) {
                return -1;
            }
            uint32_t gname = drmtap_wl_u32(payload);
            size_t off = 4u;
            char iface[64];
            if (drmtap_wl_parse_str(payload, plen, &off, iface, sizeof(iface)) < 0 ||
                off + 4u > plen) {
                return -1;
            }
            uint32_t gver = drmtap_wl_u32(payload + off);
            if (!collecting_globals) {
                if (strcmp(iface, "wl_output") == 0 ||
                    strcmp(iface, "wp_color_manager_v1") == 0) {
                    st->need_reconnect = 1;
                }
                return 0;
            }
            if (strcmp(iface, "wp_color_manager_v1") == 0 && st->cm_global_name == 0) {
                st->cm_global_name = gname;
            } else if (strcmp(iface, "wl_output") == 0 && gver > 0) {
                if (st->n_outputs < DRMTAP_WL_COLOR_MAX_OUTPUTS) {
                    drmtap_wl_color_output_t *o = &st->outputs[st->n_outputs++];
                    memset(o, 0, sizeof(*o));
                    o->global_name = gname;
                    o->global_ver = (gver >= 4u) ? 4u : gver;
                } else {
                    st->outputs_truncated = 1;
                }
            }
        } else if (op == WL_REGISTRY_EVT_GLOBAL_REMOVE && plen >= 4u) {
            uint32_t gname = drmtap_wl_u32(payload);
            if (gname == st->cm_global_name) {
                st->need_reconnect = 1;
                return 0;
            }
            for (uint32_t i = 0; i < st->n_outputs; i++) {
                if (st->outputs[i].global_name == gname) {
                    st->need_reconnect = 1;
                    break;
                }
            }
        }
        return 0;
    }

    for (uint32_t i = 0; i < st->n_outputs; i++) {
        drmtap_wl_color_output_t *o = &st->outputs[i];
        if (obj == o->wl_output_id) {
            if (op == WL_OUTPUT_EVT_MODE && plen >= 12u) {
                uint32_t flags = drmtap_wl_u32(payload);
                int32_t w = (int32_t)drmtap_wl_u32(payload + 4);
                int32_t h = (int32_t)drmtap_wl_u32(payload + 8);
                if ((flags & WL_OUTPUT_MODE_CURRENT) && w > 0 && h > 0) {
                    o->mode_w = (uint32_t)w;
                    o->mode_h = (uint32_t)h;
                }
            } else if (op == WL_OUTPUT_EVT_NAME) {
                size_t off = 0;
                (void)drmtap_wl_parse_str(payload, plen, &off, o->name, sizeof(o->name));
            }
            return 0;
        }
        if (obj == o->cmo_id && op == WP_CMO_EVT_DESC_CHANGED) {
            o->dirty = 1;
            return 0;
        }
        if (obj == o->desc_id) {
            if (op == WP_IMGDESC_EVT_READY) {
                if (st->next_id >= 0x00f00000u) {
                    st->need_reconnect = 1;
                    return -1;
                }
                uint32_t info_id = st->next_id++;
                if (drmtap_wl_send_msg1(st->fd, o->desc_id, WP_IMGDESC_REQ_GET_INFO,
                                        info_id, deadline_ms) < 0) {
                    return -1;
                }
                o->info_id = info_id;
            } else if (op == WP_IMGDESC_EVT_FAILED) {
                uint32_t old_desc = o->desc_id;
                o->desc_id = 0;
                o->have_lum = 0;
                o->ref_white = 0;
                o->max_lum = 0;
                o->target_max_lum = 0;
                if (drmtap_wl_send_msg0(st->fd, old_desc, WP_IMGDESC_REQ_DESTROY,
                                        deadline_ms) < 0) {
                    return -1;
                }
            }
            return 0;
        }
        if (obj == o->info_id) {
            if (op == WP_IMGINFO_EVT_LUMINANCES && plen >= 12u) {
                o->pend_max_lum = drmtap_wl_u32(payload + 4);
                o->pend_ref_white = drmtap_wl_u32(payload + 8);
                o->pend_have_lum = 1;
            } else if (op == WP_IMGINFO_EVT_TARGET_LUMINANCE && plen >= 8u) {
                o->pend_target_max_lum = drmtap_wl_u32(payload + 4);
            } else if (op == WP_IMGINFO_EVT_DONE) {
                o->max_lum = o->pend_max_lum;
                o->target_max_lum = o->pend_target_max_lum;
                o->ref_white = o->pend_ref_white;
                o->have_lum = o->pend_have_lum;
                o->info_id = 0; /* destructor event on compositor side */
                if (o->desc_id != 0) {
                    uint32_t old_desc = o->desc_id;
                    o->desc_id = 0;
                    if (drmtap_wl_send_msg0(st->fd, old_desc,
                                            WP_IMGDESC_REQ_DESTROY, deadline_ms) < 0) {
                        return -1;
                    }
                }
            }
            return 0;
        }
    }
    return 0;
}

/* Non-blocking recvmsg() into st->rx_buf, immediately closing any SCM_RIGHTS fds
 * (e.g. wp_image_description_info_v1.icc_file memfd). Returns >0 if bytes read,
 * 0 if EAGAIN, -1 on EOF/error/MSG_CTRUNC. */
static inline int drmtap_wl_recv_once(drmtap_wl_color_t *st) {
    if (st->rx_len >= sizeof(st->rx_buf)) {
        return -1;
    }
    struct iovec iov;
    iov.iov_base = st->rx_buf + st->rx_len;
    iov.iov_len = sizeof(st->rx_buf) - st->rx_len;
    union {
        struct cmsghdr align;
        uint8_t buf[256];
    } ctrl;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);

    ssize_t n;
    do {
        n = recvmsg(st->fd, &msg, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL;
         cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
            cm->cmsg_len >= CMSG_LEN(0)) {
            size_t fd_bytes = (size_t)cm->cmsg_len - CMSG_LEN(0);
            size_t nfds = fd_bytes / sizeof(int);
            const uint8_t *d = (const uint8_t *)CMSG_DATA(cm);
            for (size_t i = 0; i < nfds; i++) {
                int rfd = -1;
                memcpy(&rfd, d + i * sizeof(int), sizeof(rfd));
                if (rfd >= 0) {
                    close(rfd);
                }
            }
        }
    }

    if (n == 0 || (msg.msg_flags & MSG_CTRUNC)) {
        return -1;
    }
    st->rx_len += (size_t)n;
    return 1;
}

/* Parse all complete messages currently buffered in st->rx_buf. */
static inline int drmtap_wl_process_buf(drmtap_wl_color_t *st,
                                        int collecting_globals,
                                        uint64_t deadline_ms) {
    size_t pos = 0;
    while (st->rx_len - pos >= 8u) {
        uint32_t obj = drmtap_wl_u32(st->rx_buf + pos);
        uint32_t word1 = drmtap_wl_u32(st->rx_buf + pos + 4u);
        uint16_t op = (uint16_t)(word1 & 0xffffu);
        uint32_t msize = word1 >> 16;
        if (msize < 8u || (msize & 3u) != 0 || msize > sizeof(st->rx_buf)) {
            return -1;
        }
        if (st->rx_len - pos < msize) {
            break;
        }
        if (drmtap_wl_dispatch_msg(st, obj, op, st->rx_buf + pos + 8u,
                                   msize - 8u, collecting_globals,
                                   deadline_ms) < 0) {
            return -1;
        }
        pos += msize;
    }
    if (pos > 0) {
        if (pos < st->rx_len) {
            memmove(st->rx_buf, st->rx_buf + pos, st->rx_len - pos);
        }
        st->rx_len -= pos;
    }
    return 0;
}

static inline int drmtap_wl_has_pending_desc(const drmtap_wl_color_t *st) {
    for (uint32_t i = 0; i < st->n_outputs; i++) {
        if (st->outputs[i].desc_id != 0 || st->outputs[i].info_id != 0) {
            return 1;
        }
    }
    return 0;
}

static inline int drmtap_wl_has_dirty(const drmtap_wl_color_t *st) {
    for (uint32_t i = 0; i < st->n_outputs; i++) {
        if (st->outputs[i].dirty) {
            return 1;
        }
    }
    return 0;
}

static inline int drmtap_wl_wait_until(drmtap_wl_color_t *st,
                                       int wait_sync, int wait_descs,
                                       int collecting_globals,
                                       uint64_t deadline_ms) {
    for (;;) {
        if (st->need_reconnect) {
            return -1;
        }
        int done_sync = !wait_sync || st->sync_done;
        int done_descs = !wait_descs || !drmtap_wl_has_pending_desc(st);
        if (done_sync && done_descs) {
            return 0;
        }
        uint64_t now = drmtap_wl_now_ms();
        if (now >= deadline_ms) {
            return -1;
        }
        struct pollfd pfd;
        pfd.fd = st->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        uint64_t diff = deadline_ms - now;
        int rem = (diff > 10000ull) ? 10000 : (int)diff;
        int pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (pr == 0) {
            return -1;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return -1;
        }
        int rr = drmtap_wl_recv_once(st);
        if (rr < 0) {
            return -1;
        }
        if (rr > 0 && drmtap_wl_process_buf(st, collecting_globals, deadline_ms) < 0) {
            return -1;
        }
    }
}

/* Take ownership of an already-connected Wayland AF_UNIX socket fd and perform
 * the initial wp_color_manager_v1 discovery. Returns 1 when connected and ready,
 * 0 when the compositor lacks wp_color_manager_v1 or times out / errors. */
static inline int drmtap_wl_color_connect_fd(drmtap_wl_color_t *st, int fd,
                                             uint32_t timeout_ms) {
    drmtap_wl_color_close(st);
    if (fd < 0) {
        return 0;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return 0;
    }
    st->fd = fd;
    st->connected = 1;
    st->next_id = 2u;

    uint64_t deadline = drmtap_wl_now_ms() + (uint64_t)timeout_ms;

    st->registry_id = st->next_id++;
    st->sync_id = st->next_id++;
    st->sync_done = 0;
    if (drmtap_wl_send_msg1(st->fd, WL_DISPLAY_ID, WL_DISPLAY_REQ_GET_REGISTRY,
                            st->registry_id, deadline) < 0 ||
        drmtap_wl_send_msg1(st->fd, WL_DISPLAY_ID, WL_DISPLAY_REQ_SYNC,
                            st->sync_id, deadline) < 0 ||
        drmtap_wl_wait_until(st, 1, 0, 1, deadline) < 0) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
        return 0;
    }

    if (st->cm_global_name == 0 || st->n_outputs == 0) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_NOPROTO_MS;
        return 0;
    }

    st->cm_id = st->next_id++;
    if (drmtap_wl_send_bind(st->fd, st->registry_id, st->cm_global_name,
                            "wp_color_manager_v1", 1u, st->cm_id, deadline) < 0) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
        return 0;
    }

    for (uint32_t i = 0; i < st->n_outputs; i++) {
        drmtap_wl_color_output_t *o = &st->outputs[i];
        o->wl_output_id = st->next_id++;
        o->cmo_id = st->next_id++;
        if (drmtap_wl_send_bind(st->fd, st->registry_id, o->global_name,
                                "wl_output", o->global_ver, o->wl_output_id,
                                deadline) < 0 ||
            drmtap_wl_send_msg2(st->fd, st->cm_id, WP_CM_REQ_GET_OUTPUT,
                                o->cmo_id, o->wl_output_id, deadline) < 0 ||
            drmtap_wl_start_desc(st, o, deadline) < 0) {
            drmtap_wl_color_close(st);
            st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
            return 0;
        }
    }

    st->sync_id = st->next_id++;
    st->sync_done = 0;
    if (drmtap_wl_send_msg1(st->fd, WL_DISPLAY_ID, WL_DISPLAY_REQ_SYNC,
                            st->sync_id, deadline) < 0 ||
        drmtap_wl_wait_until(st, 1, 1, 0, deadline) < 0) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
        return 0;
    }

    return 1;
}

/* Non-blocking per-frame event pump. Zero work when nothing is readable on the
 * Wayland socket; refreshes any output that signalled image_description_changed. */
static inline void drmtap_wl_color_pump(drmtap_wl_color_t *st, uint32_t refresh_ms) {
    if (!st || !st->connected || st->fd < 0) {
        return;
    }
    struct pollfd pfd;
    pfd.fd = st->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 0);
    if (pr == 0 && !drmtap_wl_has_dirty(st) && !drmtap_wl_has_pending_desc(st)) {
        return;
    }
    if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
        return;
    }

    uint64_t deadline = drmtap_wl_now_ms() + (uint64_t)refresh_ms;
    if (pr > 0) {
        for (;;) {
            int rr = drmtap_wl_recv_once(st);
            if (rr < 0) {
                drmtap_wl_color_close(st);
                st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS;
                return;
            }
            if (rr == 0) {
                break;
            }
            if (drmtap_wl_process_buf(st, 0, deadline) < 0) {
                int want_reconn = st->need_reconnect;
                drmtap_wl_color_close(st);
                st->retry_after_ms = want_reconn
                    ? 0u : (drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS);
                return;
            }
        }
    }

    if (st->need_reconnect) {
        drmtap_wl_color_close(st);
        st->retry_after_ms = 0; /* reconnect immediately on next query */
        return;
    }

    int started = 0;
    for (uint32_t i = 0; i < st->n_outputs; i++) {
        if (st->outputs[i].dirty) {
            if (drmtap_wl_start_desc(st, &st->outputs[i], deadline) < 0) {
                int want_reconn = st->need_reconnect;
                drmtap_wl_color_close(st);
                st->retry_after_ms = want_reconn
                    ? 0u : (drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS);
                return;
            }
            started = 1;
        }
    }
    if ((started || drmtap_wl_has_pending_desc(st)) &&
        drmtap_wl_wait_until(st, 0, 1, 0, deadline) < 0) {
        int want_reconn = st->need_reconnect;
        drmtap_wl_color_close(st);
        st->retry_after_ms = want_reconn
            ? 0u : (drmtap_wl_now_ms() + DRMTAP_WL_COLOR_RETRY_MS);
    }
}

static inline int drmtap_wl_white_valid(const drmtap_wl_color_output_t *o) {
    return o->have_lum &&
           o->ref_white >= DRMTAP_WL_COLOR_MIN_WHITE &&
           o->ref_white <= DRMTAP_WL_COLOR_MAX_WHITE;
}

static inline int drmtap_wl_mode_matches(const drmtap_wl_color_output_t *o,
                                         uint32_t crtc_w, uint32_t crtc_h) {
    if (o->mode_w == 0 || o->mode_h == 0) {
        return 0;
    }
    return (o->mode_w == crtc_w && o->mode_h == crtc_h) ||
           (o->mode_w == crtc_h && o->mode_h == crtc_w);
}

static inline int drmtap_wl_peak_matches(const drmtap_wl_color_output_t *o,
                                         uint32_t max_nits) {
    if (max_nits == 0) {
        return 0;
    }
    uint32_t d1 = (o->max_lum > max_nits) ? (o->max_lum - max_nits)
                                          : (max_nits - o->max_lum);
    if (o->max_lum > 0 && d1 <= 5u) {
        return 1;
    }
    uint32_t d2 = (o->target_max_lum > max_nits) ? (o->target_max_lum - max_nits)
                                                 : (max_nits - o->target_max_lum);
    return (o->target_max_lum > 0 && d2 <= 5u);
}

/* Match the best output's SDR reference white (nits). Returns 0 when absent or
 * ambiguous so the caller falls back to 203 nits. */
static inline uint32_t drmtap_wl_color_lookup(const drmtap_wl_color_t *st,
                                              const char *connector_name,
                                              uint32_t crtc_w, uint32_t crtc_h,
                                              uint32_t hdr_max_nits) {
    if (!st || !st->connected || st->n_outputs == 0) {
        return 0;
    }

    uint32_t n = (st->n_outputs <= DRMTAP_WL_COLOR_MAX_OUTPUTS)
        ? st->n_outputs : DRMTAP_WL_COLOR_MAX_OUTPUTS;

    /* Tier 1: exact DRM connector name (KMS contexts). */
    if (connector_name && connector_name[0] != '\0') {
        for (uint32_t i = 0; i < n; i++) {
            const drmtap_wl_color_output_t *o = &st->outputs[i];
            if (o->name[0] != '\0' && strcmp(o->name, connector_name) == 0) {
                return drmtap_wl_white_valid(o) ? o->ref_white : 0u;
            }
        }
        return 0;
    }

    /* Render-only contexts (packet / dmabuf conversion): narrow ALL tracked
     * outputs conservatively before checking ref_white, so an output whose white
     * is unavailable still participates in ambiguity checks. Refuse unnamed
     * consensus if discovery dropped outputs beyond DRMTAP_WL_COLOR_MAX_OUTPUTS. */
    if (st->outputs_truncated) {
        return 0;
    }
    uint8_t cand[DRMTAP_WL_COLOR_MAX_OUTPUTS];
    uint32_t count = n;
    for (uint32_t i = 0; i < n; i++) {
        cand[i] = 1u;
    }

    /* Tier 2: filter by CRTC physical mode dimensions (including 90/270 rotate). */
    if (count > 1u && crtc_w > 0 && crtc_h > 0) {
        uint32_t mcount = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (cand[i] && drmtap_wl_mode_matches(&st->outputs[i], crtc_w, crtc_h)) {
                mcount++;
            }
        }
        if (mcount > 0) {
            for (uint32_t i = 0; i < n; i++) {
                if (cand[i] && !drmtap_wl_mode_matches(&st->outputs[i], crtc_w, crtc_h)) {
                    cand[i] = 0;
                }
            }
            count = mcount;
        }
    }

    /* Tier 3: filter by HDR peak luminance, or HDR headroom (max_lum > ref_white).
     * Never eliminate an output whose luminance is unknown (!have_lum): it must
     * remain in the ambiguity check below. */
    if (count > 1u && hdr_max_nits > 0) {
        uint32_t pcount = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (cand[i] && (!st->outputs[i].have_lum ||
                            drmtap_wl_peak_matches(&st->outputs[i], hdr_max_nits))) {
                pcount++;
            }
        }
        if (pcount > 0 && pcount < count) {
            for (uint32_t i = 0; i < n; i++) {
                if (cand[i] && st->outputs[i].have_lum &&
                    !drmtap_wl_peak_matches(&st->outputs[i], hdr_max_nits)) {
                    cand[i] = 0;
                }
            }
            count = pcount;
        }
    }
    if (count > 1u) {
        uint32_t hcount = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (cand[i] && (!st->outputs[i].have_lum ||
                            st->outputs[i].max_lum > st->outputs[i].ref_white)) {
                hcount++;
            }
        }
        if (hcount > 0 && hcount < count) {
            for (uint32_t i = 0; i < n; i++) {
                if (cand[i] && st->outputs[i].have_lum &&
                    st->outputs[i].max_lum <= st->outputs[i].ref_white) {
                    cand[i] = 0;
                }
            }
        }
    }

    /* Consensus: every remaining plausible output must report the same valid white. */
    uint32_t white = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!cand[i]) {
            continue;
        }
        if (!drmtap_wl_white_valid(&st->outputs[i])) {
            return 0;
        }
        if (white == 0) {
            white = st->outputs[i].ref_white;
        } else if (white != st->outputs[i].ref_white) {
            return 0;
        }
    }
    return white;
}

static inline int drmtap_wl_open_socket(void) {
    if (getauxval(AT_SECURE)) {
        return -1;
    }
    const char *disp = secure_getenv("WAYLAND_DISPLAY");
    if (!disp) {
        disp = "wayland-0";
    } else if (disp[0] == '\0') {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    int n;
    if (disp[0] == '/') {
        n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", disp);
    } else {
        const char *rt = secure_getenv("XDG_RUNTIME_DIR");
        if (!rt || rt[0] == '\0') {
            return -1;
        }
        n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", rt, disp);
    }
    if (n <= 0 || (size_t)n >= sizeof(addr.sun_path)) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0 &&
        errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Query live SDR reference white (nits) for a PQ HDR scanout. Connects lazily on
 * first PQ frame and keeps the socket open for zero-overhead per-frame polling.
 * Returns 0 when unavailable (caller uses default 203 nits). */
static inline uint32_t drmtap_wl_color_sdr_white(drmtap_wl_color_t *st,
                                                 const char *connector_name,
                                                 uint32_t crtc_w,
                                                 uint32_t crtc_h,
                                                 uint32_t hdr_max_nits) {
    if (!st) {
        return 0;
    }
    if (!st->connected) {
        uint64_t now = drmtap_wl_now_ms();
        if (now < st->retry_after_ms) {
            return 0;
        }
        int fd = drmtap_wl_open_socket();
        if (fd < 0) {
            st->retry_after_ms = now + DRMTAP_WL_COLOR_NOPROTO_MS;
            return 0;
        }
        if (!drmtap_wl_color_connect_fd(st, fd, DRMTAP_WL_COLOR_CONNECT_MS)) {
            return 0;
        }
    } else {
        drmtap_wl_color_pump(st, DRMTAP_WL_COLOR_REFRESH_MS);
        if (!st->connected && st->retry_after_ms == 0) {
            /* Hotplug requested an immediate reconnect. */
            int fd = drmtap_wl_open_socket();
            if (fd < 0) {
                st->retry_after_ms = drmtap_wl_now_ms() + DRMTAP_WL_COLOR_NOPROTO_MS;
                return 0;
            }
            if (!drmtap_wl_color_connect_fd(st, fd, DRMTAP_WL_COLOR_CONNECT_MS)) {
                return 0;
            }
        }
    }
    return drmtap_wl_color_lookup(st, connector_name, crtc_w, crtc_h, hdr_max_nits);
}

#endif /* DRMTAP_WL_COLOR_H */
