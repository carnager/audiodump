/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip):
 * cyanrip_rip_track, cyanrip_read_frame, the retry passes,
 * sample_peak_rel_amp, the ReplayGain tags and the order main() does
 * things in. Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 *
 * quit_now becomes a per-rip stop flag, and progress goes to a callback
 * instead of the terminal.
 */

#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>

#include <libavutil/bprint.h>
#include <libavutil/time.h>

#include "rip.h"
#include "disc.h"
#include "data.h"
#include "layout.h"
#include "riplog.h"
#include "checksums.h"
#include "discid.h"
#include "accurip.h"
#include "encode.h"
#include "cue.h"
#include "naming.h"
#include "release.h"
#include "cover.h"

void ad_settings_default(ad_settings *s)
{
    memset(s, 0, sizeof(*s));
    s->max_retries = 10;
    s->paranoia_level = crip_max_paranoia_level;
    s->deemphasis = 1;
    s->enable_replaygain = 1;
}

void ad_report_progress(ad_ctx *ctx, ad_track *t, int done, int total)
{
    t->progress_done = done;
    t->progress_total = total;
    if (ctx->cb.event)
        ctx->cb.event(ctx->cb.opaque, ctx, AD_EV_PROGRESS, t, NULL);
}

static void set_state(ad_ctx *ctx, enum ad_state state)
{
    if (ctx->state == state)
        return;
    ctx->state = state;
    if (ctx->cb.event)
        ctx->cb.event(ctx->cb.opaque, ctx, AD_EV_STATE, NULL, NULL);
}

#define REPLAYGAIN_REF_LOUDNESS (-18.0)

static int crip_replaygain_meta_track(ad_ctx *ctx, ad_track *t)
{
    char temp[32];

    snprintf(temp, sizeof(temp), "%.2f dB", REPLAYGAIN_REF_LOUDNESS - t->ebu_integrated);
    av_dict_set(&t->meta, "REPLAYGAIN_TRACK_GAIN", temp, 0);

    av_dict_set_int(&t->meta, "R128_TRACK_GAIN", lrintf((REPLAYGAIN_REF_LOUDNESS - t->ebu_integrated + 5) * 256), 0);

    snprintf(temp, sizeof(temp), "%.2f dB", t->ebu_range);
    av_dict_set(&t->meta, "REPLAYGAIN_TRACK_RANGE", temp, 0);

    snprintf(temp, sizeof(temp), "%.6f", powf(10, t->ebu_true_peak / 20.0));
    av_dict_set(&t->meta, "REPLAYGAIN_TRACK_PEAK", temp, 0);

    snprintf(temp, sizeof(temp), "%.2f LUFS", REPLAYGAIN_REF_LOUDNESS);
    av_dict_set(&t->meta, "REPLAYGAIN_REFERENCE_LOUDNESS", temp, 0);

    return 0;
}

static int crip_replaygain_meta_album(ad_ctx *ctx)
{
    char temp[32];

    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];

        snprintf(temp, sizeof(temp), "%.2f dB", REPLAYGAIN_REF_LOUDNESS - ctx->ebu_integrated);
        av_dict_set(&t->meta, "REPLAYGAIN_ALBUM_GAIN", temp, 0);

        av_dict_set_int(&t->meta, "R128_ALBUM_GAIN", lrintf((REPLAYGAIN_REF_LOUDNESS - ctx->ebu_integrated + 5) * 256), 0);

        snprintf(temp, sizeof(temp), "%.2f dB", ctx->ebu_range);
        av_dict_set(&t->meta, "REPLAYGAIN_ALBUM_RANGE", temp, 0);

        snprintf(temp, sizeof(temp), "%.6f", powf(10, ctx->ebu_true_peak / 20.0));
        av_dict_set(&t->meta, "REPLAYGAIN_ALBUM_PEAK", temp, 0);
    }

    return 0;
}

static void copy_album_to_track_meta(ad_ctx *ctx)
{
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        t->placeholder_title = !dict_get(t->meta, "title");
        if (!ctx->release || !dict_get(t->meta, "track"))
            av_dict_set_int(&t->meta, "track", t->number, 0);
        if (!ctx->release || !dict_get(t->meta, "tracktotal"))
            av_dict_set_int(&t->meta, "tracktotal", ctx->nb_tracks, 0);
        av_dict_copy(&t->meta, ctx->meta, AV_DICT_DONT_OVERWRITE);
    }
}

static const uint8_t silent_frame[CDIO_CD_FRAMESIZE_RAW] = { 0 };

/* Paranoia's callback has no opaque pointer, and rips on several drives
 * run side by side, each on its own thread */
static _Thread_local uint64_t *paranoia_status;

static void status_cb(long int n, paranoia_cb_mode_t status)
{
    if (paranoia_status && status >= PARANOIA_CB_READ && status <= PARANOIA_CB_FINISHED)
        paranoia_status[status]++;
}

const uint8_t *cyanrip_read_frame(ad_ctx *ctx)
{
    int err = 0;
    char *msg = NULL;

    paranoia_status = ctx->paranoia_status;

    const uint8_t *data;
    data = (void *)cdio_paranoia_read_limited(ctx->paranoia, &status_cb,
                                              ctx->settings.max_retries);

    msg = cdio_cddap_errors(ctx->drive);
    if (msg) {
        ad_error(ctx, "\ncdio error: %s\n", msg);
        cdio_cddap_free_messages(msg);
        err = 1;
    }

    if (!data) {
        if (!msg) {
            ad_error(ctx, "\nFrame read failed!\n");
            err = 1;
        }
        data = silent_frame;
    }

    ctx->total_error_count += err;

    return data;
}

static double sample_peak_rel_amp(const uint8_t *data, const int bytes)
{
    const int16_t* samples = (int16_t*)data;
    const int sample_num = bytes / 2;

    int sample_peak = 0;
    for (int i = 0; i < sample_num; ++i) {
        sample_peak = FFMAX(sample_peak, abs(samples[i]));
    }

    /* The greatest sample absolute value is abs(INT16_MIN) = 32768 */
    return (double)sample_peak/32768.0;
}

static int cyanrip_rip_track(ad_ctx *ctx, ad_track *t)
{
    int ret = 0;

    if (t->track_is_data) {
        if (ctx->settings.disable_data_tracks) {
            ad_log(ctx, "Track %i is data, skipping:\n", t->number);
        } else {
            ad_log(ctx, "Track %i is data:\n", t->number);
            ret = cyanrip_rip_data_track(ctx, t);
            if (ret < 0 || ad_should_stop(ctx))
                return ret;
            t->done = 1;
        }

        ad_log_track_end(ctx, t);
        ad_cue_track(ctx, t);
        return 0;
    }

    uint32_t start_frames_read;
    uint32_t *last_checksums = NULL;
    uint32_t nb_last_checksums = 0;
    uint32_t repeat_mode_encode = 0;
    uint32_t total_repeats = 0;
    int calc_global_peak_set = 0;
    int calc_global_peak = !ctx->settings.ripping_retries;
repeat_ripping:;
    const int frames_before_disc_start = t->frames_before_disc_start;
    const int frames = t->frames;
    const int frames_after_disc_end = t->frames_after_disc_end;
    const ptrdiff_t offs = t->partial_frame_byte_offs;
    start_frames_read = ctx->frames_read;

    t->pass = total_repeats + 1;
    set_state(ctx, t->pass > 1 ? AD_STATE_VERIFYING : AD_STATE_READING);

    cdio_paranoia_seek(ctx->paranoia, t->start_lsn, SEEK_SET);

    int start_err = ctx->total_error_count;

    /* Checksum */
    cyanrip_checksum_ctx checksum_ctx;
    crip_init_checksum_ctx(ctx, &checksum_ctx, t);

    /* Reset sample peak for this attempt - a bad sample from a discarded
     * (non-matching) repeat ripping pass must not stick around forever. */
    t->sample_peak_rel_amp = 0.0;

    /* Fill with silence to maintain track length */
    for (int i = 0; i < frames_before_disc_start; i++) {
        int bytes = CDIO_CD_FRAMESIZE_RAW;
        const uint8_t *data = silent_frame;

        if (!i && offs) {
            data += CDIO_CD_FRAMESIZE_RAW + offs;
            bytes = -offs;
        }

        crip_process_checksums(&checksum_ctx, data, bytes);

        if (!ctx->settings.ripping_retries || repeat_mode_encode) {
            ret = cyanrip_send_pcm_to_encoders(ctx, &t->enc_ctx, 1,
                                               t->dec_ctx, data, bytes, calc_global_peak);
            if (ret) {
                ad_error(ctx, "Error in decoding/sending frame: %s\n", av_err2str(ret));
                goto fail;
            }
        }
    }

    /* Read the actual CD data */
    for (int i = 0; i < frames; i++) {
        /* Detect disc removals */
        if (get_media_changed(ctx)) {
            ad_error(ctx, "\nDrive media changed, stopping!\n");
            ret = AVERROR(EINVAL);
            goto fail;
        }

        /* Flush paranoia cache if overreading into lead-out - no idea why */
        if ((t->start_lsn + i) > ctx->end_lsn)
            cdio_paranoia_seek(ctx->paranoia, t->start_lsn + i, SEEK_SET);

        int bytes = CDIO_CD_FRAMESIZE_RAW;
        const uint8_t *data = cyanrip_read_frame(ctx);

        /* Account for partial frames caused by the offset */
        if (offs > 0) {
            if (!i) {
                data  += offs;
                bytes -= offs;
            } else if ((i == (frames - 1)) && !frames_after_disc_end) {
                bytes = offs;
            }
        } else if (offs < 0) {
            if (!i && !frames_before_disc_start) {
                data += CDIO_CD_FRAMESIZE_RAW + offs;
                bytes = -offs;
            } else if (i == (frames - 1)) {
                bytes += offs;
            }
        }

        /* Stop now if requested */
        if (ad_should_stop(ctx)) {
            ad_log(ctx, "\nStopping, ripping incomplete!\n");
            break;
        }

        /* Update checksums */
        crip_process_checksums(&checksum_ctx, data, bytes);

         /* Update sample peak */
        t->sample_peak_rel_amp = FFMAX(sample_peak_rel_amp(data, bytes), t->sample_peak_rel_amp);

        /* Decode and encode */
        if (!ctx->settings.ripping_retries || repeat_mode_encode) {
            ret = cyanrip_send_pcm_to_encoders(ctx, &t->enc_ctx, 1,
                                               t->dec_ctx, data, bytes, calc_global_peak);
            if (ret < 0) {
                ad_error(ctx, "\nError in decoding/sending frame: %s\n", av_err2str(ret));
                goto fail;
            }
        }

        ctx->frames_read++;

        /* Report progress */
        t->errors = ctx->total_error_count - start_err;
        ad_report_progress(ctx, t, i + 1, frames);
    }

    /* Fill with silence to maintain track length */
    for (int i = 0; i < frames_after_disc_end; i++) {
        int bytes = CDIO_CD_FRAMESIZE_RAW;
        const uint8_t *data = silent_frame;

        if ((i == (frames_after_disc_end - 1)) && offs)
            bytes = offs;

        crip_process_checksums(&checksum_ctx, data, bytes);

        if (!ctx->settings.ripping_retries || repeat_mode_encode) {
            ret = cyanrip_send_pcm_to_encoders(ctx, &t->enc_ctx, 1,
                                               t->dec_ctx, data, bytes, calc_global_peak);
            if (ret < 0) {
                ad_error(ctx, "Error in decoding/sending frame: %s\n", av_err2str(ret));
                goto fail;
            }
        }
    }

    calc_global_peak = 0;

    crip_finalize_checksums(&checksum_ctx, t);

    if (ctx->settings.ripping_retries && !ad_should_stop(ctx)) {
        int matches = 0;
        for (int i = 0; i < nb_last_checksums; i++)
            matches += last_checksums[i] == checksum_ctx.eac_crc;

        total_repeats++;
        if (matches >= ctx->settings.ripping_retries) {
            ad_log(ctx, "\nDone; (%i out of %i matches for current checksum %08X)\n",
                   matches, ctx->settings.ripping_retries, checksum_ctx.eac_crc);
            goto finalize_ripping;
        }
        if (total_repeats >= ctx->settings.max_retries) {
            ad_log(ctx, "\nDone; (no matches found, but hit repeat limit of %i)\n",
                   ctx->settings.max_retries);
            goto finalize_ripping;
        }

        /* If the next match may be the last one, start encoding */
        if ((matches + 1) >= ctx->settings.ripping_retries ||
            (total_repeats + 1) >= ctx->settings.max_retries) {
            repeat_mode_encode = 1;
            if (!calc_global_peak_set) {
                calc_global_peak_set = 1;
                calc_global_peak = 1;
            }
        }

        ad_log(ctx, "\nRepeating ripping (%i out of %i matches for current checksum %08X)\n",
               matches, ctx->settings.ripping_retries, checksum_ctx.eac_crc);

        uint32_t *nl = av_realloc(last_checksums,
                                  (nb_last_checksums + 1)*sizeof(*last_checksums));
        if (!nl) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        last_checksums = nl;

        last_checksums[nb_last_checksums] = checksum_ctx.eac_crc;
        nb_last_checksums++;

        int err = cyanrip_reset_encoding(ctx, t);
        if (err < 0) {
            ad_error(ctx, "Error in encoding: %s\n", av_err2str(err));
            ret = err;
            goto end;
        }

        ctx->frames_read = start_frames_read;
        goto repeat_ripping;
    }

finalize_ripping:
    if (ad_should_stop(ctx))
        goto fail;

    ad_log_term(ctx, "\nFlushing encoders...\n");

    /* Flush encoders */
    ret = cyanrip_send_pcm_to_encoders(ctx, &t->enc_ctx, 1,
                                       t->dec_ctx, NULL, 0, 0);
    if (ret) {
        ad_error(ctx, "Error sending flush signal to encoders: %s\n", av_err2str(ret));
        goto end;
    }

fail:
    if (!ret && !ad_should_stop(ctx)) {
        if (ctx->total_error_count - start_err)
            ad_log(ctx, "Track %i ripped and encoded with errors.\n", t->number);
        else
            ad_log(ctx, "Track %i ripped and encoded successfully!\n", t->number);
    }

end:
    av_free(last_checksums);

    t->total_repeats = total_repeats;
    if (!ad_should_stop(ctx) && !ret) {
        cyanrip_finalize_encoding(ctx, t);
        if (ctx->settings.enable_replaygain)
            crip_replaygain_meta_track(ctx, t);
        t->done = 1;
        ad_log_track_end(ctx, t);
        ad_cue_track(ctx, t);
    } else {
        ctx->total_error_count++;
    }

    return ret;
}

static void free_track(ad_ctx *ctx, ad_track *t)
{
    if (t->enc_ctx)
        cyanrip_immediate_stop_encoding(ctx, t);
    cyanrip_end_track_encoding(&t->enc_ctx);
    cyanrip_free_dec_ctx(ctx, &t->dec_ctx);

    av_dict_free(&t->meta);
    av_freep(&t->ar_db_entries);
    ad_strv_free(&t->artist_ids, &t->nb_artist_ids);
    ad_strv_free(&t->isrcs, &t->nb_isrcs);
    av_freep(&t->disc_isrc);
    av_freep(&t->cdtext_title);
    av_freep(&t->cdtext_performer);
    av_freep(&t->path);
}

void ad_rip_free(ad_ctx **s)
{
    ad_ctx *ctx;
    if (!s || !*s)
        return;
    ctx = *s;

    for (int i = 0; i < ctx->nb_tracks; i++)
        free_track(ctx, &ctx->tracks[i]);

    cyanrip_finalize_ebur128(ctx, 0);
    ad_cover_free(&ctx->cover);
    av_freep(&ctx->mb_submission_url);
    ad_strv_free(&ctx->album_artist_ids, &ctx->nb_album_artist_ids);
    av_freep(&ctx->cdtext_title);
    av_freep(&ctx->cdtext_performer);
    av_freep(&ctx->folder_path);
    av_freep(&ctx->log_path);
    av_freep(&ctx->cue_path);
    av_freep(&ctx->cover_path);
    av_freep(&ctx->settings.dev_path);
    av_freep(&ctx->settings.folder);
    av_freep(&ctx->settings.pattern);

    ad_riplog_end(ctx);
    ad_cue_end(ctx);
    ad_disc_close(ctx);

    av_dict_free(&ctx->meta);
    av_freep(s);
}

/* The default album title, as cyanrip gives it: "Unknown disc (XXXX)",
 * after the barcode, MCN or disc ID */
static void default_album(ad_ctx *ctx)
{
    av_dict_set(&ctx->meta, "album", "Unknown disc", 0);
    av_dict_set(&ctx->meta, "comment", "audiodump "PROJECT_VERSION_STRING, 0);
    av_dict_set(&ctx->meta, "media", "CD", 0);
    const char *barcode_id = dict_get(ctx->meta, "barcode");
    const char *mcn_id = dict_get(ctx->meta, "disc_mcn");
    const char *did_id = dict_get(ctx->meta, "musicbrainz_discid");

    if (barcode_id || mcn_id || did_id) {
        char fourcc_id[5] = { '0', '0', '0', '0', '\0' };
        const char *id = NULL;

        /* Try the barcode first */
        if (barcode_id)
            id = barcode_id;

        /* Try MCN */
        if (!id && mcn_id) {
            /* Check MCN is not all zeroes (this happens often) */
            for (int i = 0; i < strlen(mcn_id); i++) {
                if (mcn_id[i] != '0') {
                    id = mcn_id;
                    break;
                }
            }
        }

        /* Otherwise just grab the discid */
        if (!id)
            id = did_id;

        strncpy(fourcc_id, id, 4);
        for (int i = 0; i < 4; i++)
            fourcc_id[i] = av_toupper(fourcc_id[i]);

        av_dict_set(&ctx->meta, "album", " (", AV_DICT_APPEND);
        av_dict_set(&ctx->meta, "album", fourcc_id, AV_DICT_APPEND);
        av_dict_set(&ctx->meta, "album", ")", AV_DICT_APPEND);
    }
    ctx->placeholder_album = 1;

    /* Set default track title */
    av_dict_set(&ctx->meta, "title", "Unknown track", 0);
}

/* Untagged rips take the TOC's track numbers and whatever CD-Text says */
static void apply_cdtext(ad_ctx *ctx)
{
    if (ctx->cdtext_title) {
        av_dict_set(&ctx->meta, "album", ctx->cdtext_title, 0);
        ctx->placeholder_album = 0;
    }
    if (ctx->cdtext_performer)
        av_dict_set(&ctx->meta, "album_artist", ctx->cdtext_performer, 0);
    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->cdtext_title)
            av_dict_set(&t->meta, "title", t->cdtext_title, 0);
        if (t->cdtext_performer)
            av_dict_set(&t->meta, "artist", t->cdtext_performer, 0);
    }
}

/* The disc's ISRC wins over the release's; the log says where they differ */
static void compare_isrcs(ad_ctx *ctx, ad_track *t)
{
    if (!t->disc_isrc || !t->nb_isrcs)
        return;
    for (int i = 0; i < t->nb_isrcs; i++)
        if (!strcmp(t->isrcs[i], t->disc_isrc))
            return;

    AVBPrint bp;
    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_AUTOMATIC);
    for (int i = 0; i < t->nb_isrcs; i++)
        av_bprintf(&bp, "%s%s", i ? ", " : "", t->isrcs[i]);
    ad_log(ctx, "Track %i: the disc's ISRC %s differs from the release's (%s), using the disc's\n",
           t->number, t->disc_isrc, bp.str);
    av_bprint_finalize(&bp, NULL);
}

static int check_targets(ad_ctx *ctx)
{
    const char *exists = NULL;

    for (int i = 0; i < ctx->nb_tracks && !exists; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->track_is_data && ctx->settings.disable_data_tracks)
            continue;
        if (ad_path_exists(t->path))
            exists = t->path;
        for (int j = i + 1; j < ctx->nb_tracks; j++) {
            if (!strcmp(t->path, ctx->tracks[j].path)) {
                ad_error(ctx, "Tracks %i and %i resolve to the same file \"%s\", "
                         "refusing to rip!\n", t->number, ctx->tracks[j].number, t->path);
                return AVERROR(EEXIST);
            }
        }
    }
    if (!exists && ad_path_exists(ctx->log_path))
        exists = ctx->log_path;
    if (!exists && ad_path_exists(ctx->cue_path))
        exists = ctx->cue_path;
    if (!exists && ctx->have_cover && ad_path_exists(ctx->cover_path))
        exists = ctx->cover_path;

    if (exists && !ctx->settings.allow_overwrite) {
        ad_error(ctx, "\"%s\" already exists, refusing to overwrite it!\n", exists);
        return AVERROR(EEXIST);
    }

    return 0;
}

static pthread_once_t log_cb_once = PTHREAD_ONCE_INIT;

int ad_rip_prepare(const ad_rip_opts *opts, const ad_callbacks *cb,
                   atomic_int *stop, ad_ctx **ctx_out)
{
    int ret = AVERROR(EINVAL);

    pthread_once(&log_cb_once, ad_av_log_install);

    ad_ctx *ctx = av_mallocz(sizeof(*ctx));
    *ctx_out = ctx;
    if (!ctx)
        return AVERROR(ENOMEM);

    ctx->settings = opts->settings;
    ctx->settings.dev_path = av_strdup(opts->settings.dev_path);
    ctx->settings.folder = av_strdup(opts->settings.folder ? opts->settings.folder : ".");
    ctx->settings.pattern = av_strdup(opts->settings.pattern ? opts->settings.pattern :
                                                               AD_DEFAULT_PATTERN);
    if (ctx->settings.offset && !ctx->settings.over_under_read_frames)
        ctx->settings.over_under_read_frames = ad_offset_frames(ctx->settings.offset);
    if (cb)
        ctx->cb = *cb;
    ctx->stop = stop;
    ctx->release = opts->release;
    ctx->medium = opts->medium;

    /* ReplayGain is only known once every track has been ripped, so the
     * files must be written after */
    ctx->separate_writeout = ctx->settings.enable_replaygain;

    set_state(ctx, AD_STATE_STARTING);

    if (ad_disc_open(ctx) < 0)
        return ret;

    /* Syntax errors would otherwise only come up mid-rip */
    char perr[256];
    if (ad_pattern_check(ctx->settings.pattern, perr, sizeof(perr)) < 0) {
        ad_error(ctx, "Invalid naming pattern \"%s\": %s!\n", ctx->settings.pattern, perr);
        return ret;
    }

    if (!ctx->settings.offset_set && (ctx->rcap & CDIO_DRIVE_CAP_READ_ISRC)) {
        ad_error(ctx, "The drive's offset is unknown! Find it, or give it, even if it is 0.\n");
        return ret;
    }

    /* Fill disc MCN */
    crip_fill_mcn(ctx);

    /* Fill discid */
    if ((ret = crip_fill_discid(ctx)) < 0)
        return ret;

    ad_fill_cdtext(ctx);

    default_album(ctx);

    /* The release the files are tagged with, or the disc's own CD-Text */
    if (ctx->release) {
        if ((ret = ad_release_apply(ctx, ctx->release, ctx->medium)) < 0)
            return ret;
    } else {
        apply_cdtext(ctx);
    }

    /* The front cover, to embed and save beside the files */
    if (ctx->release && !ctx->settings.disable_coverart)
        ad_cover_fetch(ctx);

    /* Fill in accurip data */
    if ((ret = crip_fill_accurip(ctx)) < 0)
        return ret;
    ctx->ar_audio_tracks = crip_get_accurip_ids(ctx, &ctx->ar_ids[0], &ctx->ar_ids[1],
                                                &ctx->ar_ids[2]);

    /* Where the tracks begin and end, and so what they are named */
    ad_layout_tracks(ctx);
    copy_album_to_track_meta(ctx);

    if ((ret = ad_build_paths(ctx)) < 0) {
        ad_error(ctx, "Unable to work out the file names: %s!\n", av_err2str(ret));
        return ret;
    }

    return 0;
}

enum ad_rip_result ad_rip_run(const ad_rip_opts *opts, const ad_callbacks *cb,
                              atomic_int *stop, ad_ctx **ctx_out)
{
    enum ad_rip_result result = AD_RIP_FAILED;
    int ret;

    ad_ctx *ctx = NULL;
    if (ad_rip_prepare(opts, cb, stop, &ctx) < 0) {
        if (!ctx)
            return AD_RIP_FAILED;
        goto end;
    }

    /* A target that exists is never overwritten: refuse before reading */
    if (check_targets(ctx) < 0)
        goto end;

    if ((ret = ad_mkdirs_for(ctx->log_path)) < 0) {
        ad_error(ctx, "Unable to create \"%s\": %s!\n", ctx->folder_path, av_err2str(ret));
        goto end;
    }

    /* Create log file */
    if (ad_riplog_init(ctx, ctx->log_path) < 0)
        goto end;
    if (ad_cue_init(ctx, ctx->cue_path) < 0)
        goto end;

    ad_log_start_report(ctx);
    ad_cue_start(ctx);
    ad_log_gaps(ctx);

    /* Write the cover */
    if (ctx->have_cover) {
        ad_log(ctx, "Cover art destination(s):\n    %s\n\n", ctx->cover_path);
        if (ad_cover_save(ctx, ctx->cover_path) < 0)
            goto end;
    }

    ad_log(ctx, "Tracks:\n");

    ctx->frames_to_read = ctx->duration_frames;
    if (ctx->settings.disable_data_tracks)
        for (int i = 0; i < ctx->nb_tracks; i++)
            if (ctx->tracks[i].track_is_data)
                ctx->frames_to_read -= ctx->tracks[i].frames;

    if (cyanrip_initialize_ebur128(ctx) < 0)
        goto end;

    set_state(ctx, AD_STATE_READING);

    int failed = 0;
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];

        if (ad_should_stop(ctx))
            break;

        /* Initialize, unless the track is data, which is never
         * decoded or encoded */
        if (!t->track_is_data) {
            /* Read ISRC and the preemphasis flags before creating
             * the decoder, which needs them to decide on deemphasis */
            track_read_extra(ctx, t);
            compare_isrcs(ctx, t);

            ret = cyanrip_create_dec_ctx(ctx, &t->dec_ctx, t);
            if (ret < 0) {
                ad_error(ctx, "Error initializing decoder: %s\n", av_err2str(ret));
                ctx->total_error_count++;
                failed = 1;
                break;
            }

            ret = cyanrip_init_track_encoding(ctx, &t->enc_ctx, t);
            if (ret < 0) {
                ad_error(ctx, "Error initializing encoder: %s\n", av_err2str(ret));
                ctx->total_error_count++;
                failed = 1;
                break;
            }
        }

        t->started = 1;
        if (ctx->cb.event)
            ctx->cb.event(ctx->cb.opaque, ctx, AD_EV_TRACK_START, t, NULL);

        if (cyanrip_rip_track(ctx, t)) {
            failed = 1;
            break;
        }

        if (ad_should_stop(ctx))
            break;

        if (ctx->cb.event)
            ctx->cb.event(ctx->cb.opaque, ctx, AD_EV_TRACK_DONE, t, NULL);
    }

    const int complete = !failed && !ad_should_stop(ctx);

    set_state(ctx, AD_STATE_FINISHING);

    if (complete)
        cyanrip_finalize_ebur128(ctx, 1);

    /* An unfinished track's file goes; finished ones stay */
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (!t->started || t->done)
            continue;
        if (t->enc_ctx)
            cyanrip_immediate_stop_encoding(ctx, t);
        cyanrip_end_track_encoding(&t->enc_ctx);
        if (t->path && unlink(t->path) == 0)
            ad_log(ctx, "Removed the unfinished \"%s\"\n", t->path);
    }

    if (ctx->separate_writeout) {
        /* ReplayGain for the album only when there is an album to measure */
        if (complete && ctx->settings.enable_replaygain)
            crip_replaygain_meta_album(ctx);

        /**
         * Writeout tracks.
         */
        for (int i = 0; i < ctx->nb_tracks; i++) {
            ad_track *t = &ctx->tracks[i];

            if (t->track_is_data || !t->done)
                continue;

            ret = cyanrip_writeout_track(ctx, t->enc_ctx);
            if (ret < 0) {
                ad_error(ctx, "Error encoding: %s\n", av_err2str(ret));
                failed = 1;
                break;
            }
        }
    }

    /* Wait for the encoders to finish and collect their status */
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (cyanrip_end_track_encoding(&t->enc_ctx) < 0) {
            ctx->total_error_count++;
            failed = 1;
            t->done = 0;
        }
    }

    ad_log_finish_report(ctx);

    if (failed)
        result = AD_RIP_FAILED;
    else if (ad_should_stop(ctx))
        result = AD_RIP_STOPPED;
    else
        result = AD_RIP_OK;

end:
    ad_riplog_end(ctx);
    ad_cue_end(ctx);

    /* The drive is free once the rip is over */
    ad_disc_close(ctx);

    if (ctx_out)
        *ctx_out = ctx;
    else
        ad_rip_free(&ctx);

    return result;
}
