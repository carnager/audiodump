/*
 * This file is part of audiodump. Ported from cyanrip's cyanrip_log.h,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

int ad_riplog_init(ad_ctx *ctx, const char *path);
void ad_riplog_end(ad_ctx *ctx);

void ad_log_start_report(ad_ctx *ctx);
void ad_log_gaps(ad_ctx *ctx);
void ad_log_finish_report(ad_ctx *ctx);
void ad_log_track_end(ad_ctx *ctx, ad_track *t);

/* While enabled, what FFmpeg logs on this thread up to max_av_lvl goes into
 * ctx's log; cyanrip captures the EBU R128 summaries this way */
void ad_set_av_log_capture(ad_ctx *ctx, int enable, int max_av_lvl);
void ad_av_log_install(void);

/* Into the rip log and to whoever follows the rip */
void ad_log(ad_ctx *ctx, const char *format, ...) av_printf_format(2, 3);

/* To whoever follows the rip only: what cyanrip prints to the terminal
 * without putting it into the log */
void ad_log_term(ad_ctx *ctx, const char *format, ...) av_printf_format(2, 3);

/* Logged as ad_log() does, and kept as one of the rip's errors */
void ad_error(ad_ctx *ctx, const char *format, ...) av_printf_format(2, 3);
