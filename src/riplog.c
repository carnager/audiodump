/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_log.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 *
 * The rip log keeps cyanrip's layout line for line, so the two can be set
 * side by side. What cyanrip printed to the terminal goes to the callback
 * whoever started the rip gave instead: the command line prints it, the
 * daemon puts it into its own log.
 */

#include <stdarg.h>
#include <time.h>
#include <pthread.h>

#include <libavutil/avutil.h>
#include <libavutil/bprint.h>

#include "riplog.h"
#include "accurip.h"
#include "naming.h"
#include "tags.h"

#define CLOG(FORMAT, DICT, TAG)                                                \
    if (dict_get(DICT, TAG))                                                   \
        ad_log(ctx, FORMAT, dict_get(DICT, TAG));                              \

static void emit(ad_ctx *ctx, int to_file, const char *format, va_list args)
{
    char stackbuf[1024];
    char *buf = stackbuf;

    va_list args2;
    va_copy(args2, args);
    int len = vsnprintf(stackbuf, sizeof(stackbuf), format, args2);
    va_end(args2);
    if (len < 0)
        return;
    if (len >= sizeof(stackbuf)) {
        buf = av_malloc(len + 1);
        if (!buf)
            return;
        vsnprintf(buf, len + 1, format, args);
    }

    if (ctx && to_file && ctx->logfile)
        fwrite(buf, 1, len, ctx->logfile);

    if (ctx && ctx->cb.log)
        ctx->cb.log(ctx->cb.opaque, buf);
    else if (!ctx)
        fputs(buf, stderr);

    if (buf != stackbuf)
        av_free(buf);
}

void ad_log(ad_ctx *ctx, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    emit(ctx, 1, format, args);
    va_end(args);
}

void ad_log_term(ad_ctx *ctx, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    emit(ctx, 0, format, args);
    va_end(args);
}

void ad_error(ad_ctx *ctx, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    emit(ctx, 1, format, args);
    va_end(args);

    if (!ctx || !ctx->cb.event)
        return;

    char msg[1024];
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);

    /* The terminal's line breaks are no part of the message */
    char *s = msg + strspn(msg, "\r\n ");
    size_t l = strlen(s);
    while (l && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' '))
        s[--l] = '\0';

    ctx->cb.event(ctx->cb.opaque, ctx, AD_EV_ERROR, NULL, s);
}

static void print_offsets(ad_ctx *ctx, ad_track *t)
{
    if (t->pregap_lsn != CDIO_INVALID_LSN) {
        char pregap_duration[16];
        lsn_t pregap_end = t->merged_pregap_end != CDIO_INVALID_LSN ? t->merged_pregap_end :
                                                                      t->start_lsn_sig;
        cyanrip_frames_to_duration(pregap_end - t->pregap_lsn, pregap_duration);

        ad_log(ctx, "    Pregap LSN:  %i (duration: %s)\n",
               t->pregap_lsn, pregap_duration);
    } else {
        ad_log(ctx, "    Pregap LSN:  none\n");
    }

    if (t->frames_before_disc_start)
        ad_log(ctx, "    Prepended:   %i frames of silence\n", t->frames_before_disc_start);
    ad_log(ctx,     "    Start LSN:   %i", t->start_lsn_sig);
    if (t->start_lsn != t->start_lsn_sig)
        ad_log(ctx, " (with offset: %i)\n", t->start_lsn);
    else
        ad_log(ctx, "\n");

    ad_log(ctx,     "    End LSN:     %i", t->end_lsn_sig);
    if (t->end_lsn != t->end_lsn_sig)
        ad_log(ctx, " (with offset: %i)\n", t->end_lsn);
    else
        ad_log(ctx, "\n");

    if (t->frames_after_disc_end)
        ad_log(ctx, "    Appended:    %i frames of silence\n", t->frames_after_disc_end);
}

void ad_log_track_end(ad_ctx *ctx, ad_track *t)
{
    /* What's read includes the frames the offset needs, the track doesn't */
    char length[16];
    cyanrip_frames_to_duration(t->track_is_data ? t->frames :
                               t->nb_samples / (CDIO_CD_FRAMESIZE_RAW >> 2), length);

    ad_log(ctx, "  Preemphasis:   ");
    if (!t->preemphasis) {
        ad_log(ctx, "none detected");

        if (ctx->settings.force_deemphasis)
            ad_log(ctx, " (deemphasis forced)\n");
        else
            ad_log(ctx, "\n");
    } else {
        if (t->preemphasis_in_subcode)
            ad_log(ctx, "present (subcode)");
        else
            ad_log(ctx, "present (TOC)");

        if (ctx->settings.deemphasis || ctx->settings.force_deemphasis)
            ad_log(ctx, " (deemphasis applied)\n");
        else
            ad_log(ctx, "\n");
    }

    ad_log(ctx, "\n  Properties:\n");

    if (t->track_is_data) {
        ad_log(ctx, "    Data bytes:  %i (%.2f Mib)\n",
               t->frames*CDIO_CD_FRAMESIZE_RAW,
               t->frames*CDIO_CD_FRAMESIZE_RAW / (1024.0 * 1024.0));
        ad_log(ctx, "    Frames:      %u\n", t->end_lsn_sig - t->start_lsn_sig + 1);
        print_offsets(ctx, t);

        if (t->computed_crcs) {
            ad_log(ctx, "\n  CRC32:         %08X\n", t->eac_crc);
            if (!t->edc_sectors)
                ad_log(ctx, "  Sector EDC:    none to check\n");
            else if (t->edc_errors)
                ad_log(ctx, "  Sector EDC:    %i of %i sectors mismatched\n",
                       t->edc_errors, t->edc_sectors);
            else
                ad_log(ctx, "  Sector EDC:    all %i sectors match\n", t->edc_sectors);
        }

        if (!ctx->settings.disable_data_tracks && t->path)
            ad_log(ctx, "\n  File(s):\n    %s\n", t->path);

        ad_log(ctx, "\n");
        return;
    }

    ad_log(ctx, "    Duration:    %s\n", length);
    ad_log(ctx, "    Samples:     %zu\n", t->nb_samples);
    ad_log(ctx, "    Frames:      %u\n", t->end_lsn_sig - t->start_lsn_sig + 1);
    ad_log(ctx, "    Sample peak: %.6f\n", t->sample_peak_rel_amp);

    print_offsets(ctx, t);

    int has_ar = t->ar_db_status == CYANRIP_ACCUDB_FOUND;

    if (t->computed_crcs) {
        ad_log(ctx, "\n  EAC CRC32:     %08X", t->eac_crc);
        if (t->total_repeats)
            ad_log(ctx, " (after %i rips)\n", t->total_repeats);
        else
            ad_log(ctx, "\n");
    }

    ad_log(ctx, "  Accurip:       %s",
           ctx->settings.disable_accurip ? "disabled" :
           has_ar ? "disc found in database" : "not found");
    if (has_ar)
        ad_log(ctx, " (max confidence: %i)\n", t->ar_db_max_confidence);
    else
        ad_log(ctx, "\n");

    if (t->computed_crcs) {
        int match_v1 = has_ar ? crip_find_ar(t, t->acurip_checksum_v1, 0) : 0;
        int match_v2 = has_ar ? crip_find_ar(t, t->acurip_checksum_v2, 0) : 0;

        ad_log(ctx, "    Accurip v1:  %08X", t->acurip_checksum_v1);
        if (has_ar && match_v1 > 0)
            ad_log(ctx, " (accurately ripped, confidence %i)\n", match_v1);
        else if (has_ar && (match_v2 < 1))
            ad_log(ctx, " (not found, either a new pressing, or bad rip)\n");
        else
            ad_log(ctx, "\n");

        ad_log(ctx, "    Accurip v2:  %08X", t->acurip_checksum_v2);
        if (has_ar && (match_v2 > 0))
            ad_log(ctx, " (accurately ripped, confidence %i)\n", match_v2);
        else if (has_ar && (match_v1 < 0))
            ad_log(ctx, " (not found, either a new pressing, or bad rip)\n");
        else
            ad_log(ctx, "\n");

        if (!has_ar || ((match_v1 < 0) && (match_v2 < 0))) {
            int match_450 = has_ar ? crip_find_ar(t, t->acurip_checksum_v1_450, 1) : 0;

            ad_log(ctx, "    Accurip 450: %08X", t->acurip_checksum_v1_450);
            if (has_ar && (match_450 > (3*(t->ar_db_max_confidence+1)/4)) && (t->acurip_checksum_v1_450 == 0x0)) {
                ad_log(ctx, " (match found, confidence %i, but a checksum of 0 is meaningless)\n",
                       match_450);
            } else if (has_ar && (match_450 > (3*(t->ar_db_max_confidence+1)/4))) {
                ad_log(ctx, " (matches Accurip DB, confidence %i, track is partially accurately ripped)\n",
                       match_450);
            } else if (has_ar) {
                ad_log(ctx, " (not found)\n");
            } else {
                ad_log(ctx, "\n");
            }
        }
    }

    /* What the file is tagged with, rather than cyanrip's internal names */
    ad_log(ctx, "\n  Metadata:\n");

    AVDictionary *tags = NULL;
    ad_tags_for_track(ctx, t, &tags);

    int max_key_len = 0;
    const AVDictionaryEntry *d = NULL;
    while ((d = av_dict_get(tags, "", d, AV_DICT_IGNORE_SUFFIX)))
        max_key_len = FFMAX(strlen(d->key), max_key_len);

    d = NULL;
    while ((d = av_dict_get(tags, "", d, AV_DICT_IGNORE_SUFFIX))) {
        int key_len = strlen(d->key);
        ad_log(ctx, "    %s: ", d->key);
        for (int i = 0; i < (max_key_len - key_len); i++)
            ad_log(ctx, " ");
        ad_log(ctx, "%s\n", d->value);
    }
    if (!tags)
        ad_log(ctx, "    none\n");
    av_dict_free(&tags);

    if (ctx->have_cover && ctx->cover.params) {
        const char *codec_name;
        const AVCodecDescriptor *cd = avcodec_descriptor_get(ctx->cover.params->codec_id);
        if (cd)
            codec_name = cd->long_name;
        else
            codec_name = avcodec_get_name(ctx->cover.params->codec_id);

        ad_log(ctx, "\n  Embedded cover art:\n    Front: %ix%i %s\n",
               ctx->cover.params->width, ctx->cover.params->height, codec_name);
    }

    if (t->path)
        ad_log(ctx, "\n  File(s):\n    %s\n", t->path);

    ad_log(ctx, "\n");
}

void ad_log_start_report(ad_ctx *ctx)
{
    ad_log(ctx, "audiodump %s\n", PROJECT_VERSION_STRING);
    cdio_hwinfo_t hwinfo;
    const int hwinfo_success = cdio_get_hwinfo(ctx->cdio, &hwinfo);
    if (!hwinfo_success)
        ad_log(ctx, "Drive used:     error retrieving drive info\n");
    else
        ad_log(ctx, "Drive used:     %s %s (revision %s)\n", hwinfo.psz_vendor, hwinfo.psz_model, hwinfo.psz_revision);
    ad_log(ctx, "System device:  %s\n", ctx->settings.dev_path);
    if (ctx->drive->drive_model)
        ad_log(ctx, "Device model:   %s\n", ctx->drive->drive_model);
    ad_log(ctx, "Offset:         %c%i %s\n", ctx->settings.offset >= 0 ? '+' : '-', abs(ctx->settings.offset),
           abs(ctx->settings.offset) == 1 ? "sample" : "samples");
    ad_log(ctx, "%s%c%i %s\n",
           ctx->settings.over_under_read_frames < 0 ? "Underread:      " : "Overread:       ",
           ctx->settings.over_under_read_frames >= 0 ? '+' : '-',
           abs(ctx->settings.over_under_read_frames),
           abs(ctx->settings.over_under_read_frames) == 1 ? "frame" : "frames");
    ad_log(ctx, "%s%s\n",
           ctx->settings.over_under_read_frames < 0 ? "Underread mode: " : "Overread mode:  ",
           ctx->settings.overread_leadinout ? "read in lead-in/lead-out" : "fill with silence in lead-in/lead-out");
    if (ctx->settings.speed)
        ad_log(ctx, "Speed:          %ix\n", ctx->settings.speed);
    else
        ad_log(ctx, "Speed:          default\n");
    ad_log(ctx, "C2 errors:      %s by drive\n", (ctx->rcap & CDIO_DRIVE_CAP_READ_C2_ERRS) ?
           "supported" : "unsupported");
    if (ctx->settings.paranoia_level == crip_max_paranoia_level)
        ad_log(ctx, "Paranoia level: %s\n", "max");
    else if (ctx->settings.paranoia_level == 0)
        ad_log(ctx, "Paranoia level: %s\n", "none");
    else
        ad_log(ctx, "Paranoia level: %i\n", ctx->settings.paranoia_level);
    ad_log(ctx, "Frame retries:  %i\n", ctx->settings.max_retries);
    ad_log(ctx, "HDCD decoding:  disabled\n");

    ad_log(ctx, "Album Art:      %s\n", ctx->have_cover ? "Front (From: Cover Art DB)" : "none");

    ad_log(ctx, "Outputs:        flac\n");
    CLOG("Disc number:    %s\n", ctx->meta, "disc");
    CLOG("Total discs:    %s\n", ctx->meta, "totaldiscs");
    ad_log(ctx, "Disc tracks:    %i\n", ctx->nb_cd_tracks);
    ad_log(ctx, "Tracks to rip:  all\n");

    char duration[16];
    cyanrip_frames_to_duration(ctx->duration_frames, duration);

    CLOG("DiscID:         %s\n", ctx->meta, "musicbrainz_discid")
    CLOG("Release ID:     %s\n", ctx->meta, "musicbrainz_albumid")
    CLOG("CDDB ID:        %s\n", ctx->meta, "cddb")
    CLOG("Disc MCN:       %s\n", ctx->meta, "disc_mcn")
    if (ctx->release && ctx->fit_note[0])
        ad_log(ctx, "Release fit:    %s\n", ctx->fit_note);
    CLOG("Album:          %s\n", ctx->meta, "album")
    CLOG("Album artist:   %s\n", ctx->meta, "album_artist")

    if (ctx->ar_audio_tracks)
        ad_log(ctx, "AccurateRip ID: %08x-%08x-%08x\n",
               ctx->ar_ids[0], ctx->ar_ids[1], ctx->ar_ids[2]);

    ad_log(ctx, "AccurateRip:    %s\n", ctx->ar_db_status == CYANRIP_ACCUDB_ERROR ? "error" :
                                       ctx->ar_db_status == CYANRIP_ACCUDB_NOT_FOUND ? "not found" :
                                       ctx->ar_db_status == CYANRIP_ACCUDB_FOUND ? "found" :
                                       ctx->ar_db_status == CYANRIP_ACCUDB_MISMATCH ? "mismatch" :
                                       "disabled");

    ad_log(ctx, "Total time:     %s\n", duration);

    ad_log(ctx, "\n");
}

void ad_log_gaps(ad_ctx *ctx)
{
    ad_log(ctx, "Gaps:\n");

    for (int i = 0; i < ctx->nb_gaps; i++) {
        const ad_gap_note *g = &ctx->gaps[i];
        switch (g->kind) {
        case AD_GAP_LEADIN_BEFORE_PREGAP:
            ad_log(ctx, "    %i frame gap between lead-in and track 1 pregap, merging into pregap\n",
                   g->frames);
            break;
        case AD_GAP_LEADIN_UNMARKED:
            ad_log(ctx, "    %i frame unmarked gap between lead-in and track 1, marking as a pregap\n",
                   g->frames);
            break;
        case AD_GAP_PREGAP:
            ad_log(ctx, "    %i frame pregap in track %i, ", g->frames, g->track);
            switch (g->action) {
            case AD_PREGAP_DEFAULT:
                if (g->other < 0)
                    ad_log(ctx, "unmerged\n");
                else
                    ad_log(ctx, "merging into track %i\n", g->other);
                break;
            case AD_PREGAP_DROP:
                ad_log(ctx, "dropping\n");
                break;
            case AD_PREGAP_MERGE:
                ad_log(ctx, "merging\n");
                break;
            case AD_PREGAP_TRACK:
                ad_log(ctx, "splitting off into a new track, number %i\n", g->new_number);
                break;
            }
            break;
        case AD_GAP_DISCONTINUITY:
            ad_log(ctx, "    %i frame discontinuity between tracks %i and %i, ",
                   g->frames, g->track, g->other);
            if (g->padded)
                ad_log(ctx, "padding track %i\n", g->other);
            else
                ad_log(ctx, "ignoring\n");
            break;
        case AD_GAP_LEADOUT:
            ad_log(ctx, "    %i frame gap between last track and lead-out, padding track\n",
                   g->frames);
            break;
        }
    }

    ad_log(ctx, "%s\n", ctx->nb_gaps ? "" : "    None signalled\n");
}

void ad_log_finish_report(ad_ctx *ctx)
{
    char t_s[64];
    time_t t_c = time(NULL);
    struct tm t_l;
    localtime_r(&t_c, &t_l);
    strftime(t_s, sizeof(t_s), "%Y-%m-%dT%H:%M:%S", &t_l);

    if (ctx->ar_db_status == CYANRIP_ACCUDB_FOUND) {
        int accurip_verified = 0;
        int accurip_partial = 0;
        for (int i = 0; i < ctx->nb_tracks; i++) {
            ad_track *t = &ctx->tracks[i];
            if (t->ar_db_status == CYANRIP_ACCUDB_FOUND) {
                if ((crip_find_ar(t, t->acurip_checksum_v1, 0) > 0) ||
                    (crip_find_ar(t, t->acurip_checksum_v2, 0) > 0))
                    accurip_verified++;
                else if (crip_find_ar(t, t->acurip_checksum_v1_450, 1) > (3*(t->ar_db_max_confidence+1)/4) &&
                         t->acurip_checksum_v1_450)
                    accurip_partial++;
            }
        }
        ad_log(ctx, "Tracks ripped accurately: %i/%i\n", accurip_verified, ctx->nb_tracks);
        if (accurip_partial)
            ad_log(ctx, "Tracks ripped partially accurately: %i/%i\n",
                   accurip_partial, ctx->nb_tracks - accurip_verified);
        ad_log(ctx, "\n");
    }

    int has_status = 0;
    ad_log(ctx, "Paranoia status counts:\n");

#define PCHECK(PROP)                                                           \
    if (ctx->paranoia_status[PARANOIA_CB_ ## PROP]) {                          \
        const char *pstr = "  " #PROP ": ";                                    \
        ad_log(ctx, "%s", pstr);                                               \
        int padding = strlen("  FIXUP_DROPPED: ") - strlen(pstr);              \
        for (int i = 0; i < padding; i++)                                      \
            ad_log(ctx, " ");                                                  \
        ad_log(ctx, "%lu\n", (unsigned long)ctx->paranoia_status[PARANOIA_CB_ ## PROP]); \
        has_status |= !!ctx->paranoia_status[PARANOIA_CB_ ## PROP];            \
    }

    PCHECK(READ)
    PCHECK(VERIFY)
    PCHECK(FIXUP_EDGE)
    PCHECK(FIXUP_ATOM)
    PCHECK(SCRATCH)
    PCHECK(REPAIR)
    PCHECK(SKIP)
    PCHECK(DRIFT)
    PCHECK(BACKOFF)
    PCHECK(OVERLAP)
    PCHECK(FIXUP_DROPPED)
    PCHECK(FIXUP_DUPED)
    PCHECK(READERR)
    PCHECK(CACHEERR)
    PCHECK(WROTE)
    PCHECK(FINISHED)
    ad_log(ctx, "%s\n", has_status ? "" : "  none\n");

#undef PCHECK

    ad_log(ctx, "Ripping errors: %i\n", ctx->total_error_count);
    ad_log(ctx, "Ripping finished at %s\n", t_s);
}

int ad_riplog_init(ad_ctx *ctx, const char *path)
{
    ctx->logfile = fopen(path, "wb");
    if (!ctx->logfile) {
        ad_error(ctx, "Couldn't open path \"%s\" for writing: %s!\n",
                 path, av_err2str(AVERROR(errno)));
        return AVERROR(errno);
    }
    return 0;
}

void ad_riplog_end(ad_ctx *ctx)
{
    if (!ctx->logfile)
        return;
    fclose(ctx->logfile);
    ctx->logfile = NULL;
}

/* The capture is per thread, as rips on different drives run side by side */
static _Thread_local ad_ctx *av_capture_ctx = NULL;
static _Thread_local int av_max_log_level = AV_LOG_QUIET;

static void av_log_capture(void *ptr, int lvl, const char *format,
                           va_list args)
{
    if (!av_capture_ctx || lvl > av_max_log_level)
        return;

    va_list args2;
    va_copy(args2, args);
    emit(av_capture_ctx, 1, format, args2);
    va_end(args2);
}

void ad_av_log_install(void)
{
    av_log_set_callback(av_log_capture);
}

void ad_set_av_log_capture(ad_ctx *ctx, int enable, int max_av_lvl)
{
    if (enable) {
        av_capture_ctx = ctx;
        av_max_log_level = max_av_lvl;
    } else {
        av_capture_ctx = NULL;
        av_max_log_level = AV_LOG_QUIET;
    }
}
