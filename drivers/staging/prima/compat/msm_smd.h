/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_SMD_H
#define V500_SMD_H
#include <linux/delay.h>
typedef struct v500_smd smd_channel_t;
enum { SMD_APPS_WCNSS, SMD_EVENT_OPEN, SMD_EVENT_CLOSE, SMD_EVENT_DATA,
       SMD_EVENT_STATUS, SMD_EVENT_REOPEN_READY };
int smd_named_open_on_edge(const char *, unsigned int, smd_channel_t **,
                           void *, void (*)(void *, unsigned));
int smd_read_avail(smd_channel_t *);
int smd_cur_packet_size(smd_channel_t *);
int smd_read(smd_channel_t *, void *, int);
int smd_write_avail(smd_channel_t *);
int smd_write(smd_channel_t *, const void *, int);
void smd_enable_read_intr(smd_channel_t *);
void smd_disable_read_intr(smd_channel_t *);
int smd_close(smd_channel_t *);
#endif
