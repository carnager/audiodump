/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip):
 * cyanrip_ctx_init, crip_fill_mcn, track_read_extra, get_media_changed.
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 *
 * The TOC and its facts also come out as a plain struct, ad_disc_info, so
 * the API can return them without starting a rip.
 */

#include <pthread.h>
#include <cdio/mmc.h>
#include <cdio/util.h>
#include <cdio/cdtext.h>

#include <libavutil/time.h>
#include <libavutil/bprint.h>

#include "disc.h"
#include "riplog.h"
#include "discid.h"
#include "accurip.h"
#include "fault.h"

/* Disc images have no cache to defeat, but paranoia verifies by
 * overlapping reads of a c_block, which is cachemodel sectors long: one
 * sector, as cyanrip sets, leaves nothing to verify with, and every frame
 * is skipped as unverifiable (silence at max paranoia). As many as a drive
 * reads at once does it. */
#define AD_IMAGE_CACHEMODEL 26

static const paranoia_mode_t paranoia_level_map[] = {
    [0] = PARANOIA_MODE_DISABLE, /* Disable everything */
    [1] = PARANOIA_MODE_OVERLAP, /* Perform overlapped reads */
    [2] = PARANOIA_MODE_OVERLAP | PARANOIA_MODE_VERIFY, /* Perform and verify overlapped reads */
    [3] = PARANOIA_MODE_FULL ^ PARANOIA_MODE_NEVERSKIP, /* Maximum, but do allow skipping sectors */
};
const int crip_max_paranoia_level = (sizeof(paranoia_level_map) / sizeof(paranoia_level_map[0])) - 1;

/* Some drives take several ms to answer, and the rip loops ask once per frame */
#define MEDIA_CHECK_INTERVAL_US 1000000 /* one second */

int get_media_changed(ad_ctx *ctx)
{
    const int64_t now = av_gettime_relative();
    if (ctx->last_media_check && now - ctx->last_media_check < MEDIA_CHECK_INTERVAL_US)
        return 0;
    ctx->last_media_check = now;
    const int ret = cdio_get_media_changed(ctx->cdio);
    return ret != 0 && ret != DRIVER_OP_UNSUPPORTED;
}

/*
* Whether the string ends with suffix
*/
static int cyanrip_ends_with(const char *str, const char *suffix)
{
    size_t lenstr = strlen(str);
    size_t lensuffix = strlen(suffix);

    if (lensuffix > lenstr)
        return 0;

    return !strncmp(str + lenstr - lensuffix, suffix, lensuffix);
}

int ad_dev_is_image(const char *dev_path)
{
    return cyanrip_ends_with(dev_path, ".bin") || cyanrip_ends_with(dev_path, ".cue") ||
           cyanrip_ends_with(dev_path, ".nrg") || cyanrip_ends_with(dev_path, ".toc");
}

/*
* Open device
 */
CdIo_t *ad_open_dev(const char *dev_path)
{
    if (cyanrip_ends_with(dev_path, ".bin"))
        return cdio_open_bincue(dev_path);
    else if (cyanrip_ends_with(dev_path, ".cue"))
        return cdio_open_cue(dev_path);
    else if (cyanrip_ends_with(dev_path, ".nrg"))
        return cdio_open_nrg(dev_path);
    else if (cyanrip_ends_with(dev_path, ".toc"))
        return cdio_open_cdrdao(dev_path);

    return cdio_open(dev_path, DRIVER_UNKNOWN);
}

void ad_disc_close(ad_ctx *ctx)
{
    if (ctx->paranoia)
        cdio_paranoia_free(ctx->paranoia);
    ctx->paranoia = NULL;
    if (ctx->drive) {
        ad_fault_uninstall(ctx->drive);
        cdio_cddap_close_no_free_cdio(ctx->drive);
    }
    ctx->drive = NULL;
    if (ctx->cdio)
        cdio_destroy(ctx->cdio);
    ctx->cdio = NULL;
}

static pthread_once_t cdio_once = PTHREAD_ONCE_INIT;

static void cdio_init_once(void)
{
    cdio_init();
}

int ad_disc_open(ad_ctx *ctx)
{
    pthread_once(&cdio_once, cdio_init_once);

    if (!ctx->settings.dev_path) {
        ad_error(ctx, "No device given!\n");
        return AVERROR(EINVAL);
    }

    ctx->cdio = ad_open_dev(ctx->settings.dev_path);
    if (!ctx->cdio) {
        ad_error(ctx, "Unable to open device: %s\n", ctx->settings.dev_path);
        return AVERROR(EINVAL);
    }

    cdio_get_drive_cap(ctx->cdio, &ctx->rcap, &ctx->wcap, &ctx->mcap);

    char *msg = NULL;
    if (!(ctx->drive = cdio_cddap_identify_cdio(ctx->cdio, CDDA_MESSAGE_LOGIT, &msg))) {
        ad_error(ctx, "Unable to init cddap context!%s%s\n",
                 msg ? " cdio: " : "", msg ? msg : "");
        if (msg)
            cdio_cddap_free_messages(msg);
        ad_disc_close(ctx);
        return AVERROR(EINVAL);
    }

    if (msg) {
        ad_log_term(ctx, "%s\n", msg);
        cdio_cddap_free_messages(msg);
    }

    ad_log_term(ctx, "Opening drive...\n");
    int ret = cdio_cddap_open(ctx->drive);
    if (ret < 0) {
        ad_error(ctx, "Unable to open device!\n");
        ad_disc_close(ctx);
        return AVERROR(EINVAL);
    }

    cdio_cddap_verbose_set(ctx->drive, CDDA_MESSAGE_LOGIT, CDDA_MESSAGE_FORGETIT);

    /* Faults on purpose, for the tests */
    ad_fault_install(ctx->drive, getenv("AUDIODUMP_FAULTS"));

    /* Drives may not advertise a speed setting they honour, so try anyway */
    if (ctx->settings.speed) {
        ret = cdio_cddap_speed_set(ctx->drive, ctx->settings.speed);
        msg = cdio_cddap_errors(ctx->drive);
        if (msg) {
            ad_log(ctx, "cdio error: %s\n", msg);
            cdio_cddap_free_messages(msg);
        }
        if (ret) {
            ad_error(ctx, "Device does not support changing speeds!\n");
            ad_disc_close(ctx);
            return AVERROR(EINVAL);
        }
    }

    ctx->paranoia = cdio_paranoia_init(ctx->drive);
    if (!ctx->paranoia) {
        ad_error(ctx, "Unable to init paranoia!\n");
        ad_disc_close(ctx);
        return AVERROR(EINVAL);
    }

    int level = av_clip(ctx->settings.paranoia_level, 0, crip_max_paranoia_level);
    cdio_paranoia_modeset(ctx->paranoia, paranoia_level_map[level]);

    /* Disc images have no hardware cache to defeat; paranoia's cache probe
     * reads cachemodel sectors past the seek target on backseeks, which
     * beyond the leadout gets counted as a read error. 1, not 0, as the
     * cachemodel size is also the c_block read chunk size, and 0 never
     * makes progress */
    switch (cdio_get_driver_id(ctx->cdio)) {
    case DRIVER_BINCUE:
    case DRIVER_NRG:
    case DRIVER_CDRDAO:
        /* (Without verification, cyanrip's 1 keeps the logs alike) */
        cdio_paranoia_cachemodel_size(ctx->paranoia, level ? AD_IMAGE_CACHEMODEL : 1);
        break;
    default:
        break;
    }

    ctx->start_lsn = 0;

    ctx->end_lsn = cdio_get_track_lsn(ctx->cdio, CDIO_CDROM_LEADOUT_TRACK) - 1;
    ctx->duration_frames = ctx->end_lsn - ctx->start_lsn + 1;

    ctx->nb_tracks = ctx->nb_cd_tracks = cdio_cddap_tracks(ctx->drive);
    if ((ctx->nb_tracks < 1) || (ctx->nb_tracks > CDIO_CD_MAX_TRACKS)) {
        ad_error(ctx, "Invalid number of tracks: %i!\n", ctx->nb_tracks);
        ctx->nb_tracks = ctx->nb_cd_tracks = 0;
        ad_disc_close(ctx);
        return AVERROR(EINVAL);
    }

    int first_track_nb = cdio_get_first_track_num(ctx->cdio);

    /* Drives report where the last session starts, disc images usually don't */
    lsn_t last_session_lsn;
    int single_session =
        cdio_get_last_session(ctx->cdio, &last_session_lsn) == DRIVER_OP_SUCCESS &&
        last_session_lsn <= cdio_get_track_lsn(ctx->cdio, first_track_nb);

    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];

        t->index = i + 1;
        t->number = t->cd_track_number = i + first_track_nb;
        t->track_is_data = !cdio_cddap_track_audiop(ctx->drive, t->number);
        if (t->track_is_data) {
            track_format_t format = cdio_get_track_format(ctx->cdio, t->number);
            t->data_mode = (format == TRACK_FORMAT_XA || format == TRACK_FORMAT_CDI ||
                            format == TRACK_FORMAT_PSX) ? 2 : 1;
        }
        t->pregap_lsn = cdio_get_track_pregap_lsn(ctx->cdio, t->number);
        t->dropped_pregap_start = CDIO_INVALID_LSN;
        t->merged_pregap_end = CDIO_INVALID_LSN;
        t->start_lsn = cdio_get_track_lsn(ctx->cdio, t->number);
        t->end_lsn = cdio_get_track_last_lsn(ctx->cdio, t->number);

        if ((i == (ctx->nb_cd_tracks - 1)) && (t->end_lsn == CDIO_INVALID_LSN)) {
            t->end_lsn = ctx->end_lsn;
        } else if (t->end_lsn == CDIO_INVALID_LSN) {
            ad_error(ctx, "CDIO returned invalid track %i end LSN\n", t->index);
            ad_disc_close(ctx);
            return AVERROR(EINVAL);
        }

        t->start_lsn_sig = t->start_lsn;
        t->end_lsn_sig = t->end_lsn;

        if (t->track_is_data) {
            /* Pregap actions are indexed by track number - 1 */
            if (ctx->settings.pregap_action[t->number - 1] == AD_PREGAP_DEFAULT)
                ctx->settings.pregap_action[t->number - 1] = AD_PREGAP_DROP;
            if (ctx->settings.pregap_action[t->number - 0] == AD_PREGAP_DEFAULT)
                ctx->settings.pregap_action[t->number - 0] = AD_PREGAP_DROP;

            /* On an Enhanced CD the trailing data track sits in a second
             * session, and the last audio track's TOC end swallows session
             * 1's lead-out, session 2's lead-in and the pregap. Only guess
             * at that if the drive gave no pregap to go by, and didn't say
             * the disc is single session, which a mixed mode CD is. */
            if ((i == (ctx->nb_cd_tracks - 1)) && (i > 0) &&
                (t->pregap_lsn == CDIO_INVALID_LSN) && !single_session) {
                ctx->tracks[i - 1].end_lsn -= CRIP_XA_INTERVAL;
                t->pregap_lsn = ctx->tracks[i - 1].end_lsn + 1;
            }
        }
    }

    /* MusicBrainz and CDDB identify a disc by its audio tracks alone.
     * libdiscid's mb_disc_load_toc() stands the first track following the
     * last audio one in for the lead-out, one session gap earlier, no
     * matter whether the disc really has a second session. Do the same,
     * or neither ID will match. AccurateRip keeps the real lead-out. */
    ctx->id_leadout_lsn = ctx->end_lsn + 1;
    for (int i = ctx->nb_cd_tracks - 1; i >= 0; i--) {
        if (ctx->tracks[i].track_is_data)
            continue;
        if (i < (ctx->nb_cd_tracks - 1))
            ctx->id_leadout_lsn = ctx->tracks[i + 1].start_lsn - CRIP_XA_INTERVAL;
        break;
    }

    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->track_is_data)
            continue;
        t->acurip_track_is_first = 1;
        break;
    }

    for (int i = ctx->nb_cd_tracks - 1; i >= 0; i--) {
        ad_track *t = &ctx->tracks[i];
        if (t->track_is_data)
            continue;
        t->acurip_track_is_last = 1;
        break;
    }

    /* For hot removal detection - init this so we can detect changes */
    get_media_changed(ctx);

    return 0;
}

void crip_fill_mcn(ad_ctx *ctx)
{
    /* Get disc MCN */
    if (ctx->rcap & CDIO_DRIVE_CAP_READ_MCN) {
        const char *mcn = cdio_get_mcn(ctx->cdio);
        if (mcn) {
            if (crip_code_is_set(mcn))
                av_dict_set(&ctx->meta, "disc_mcn", mcn, 0);
            cdio_free((void *)mcn);
        }
    }
}

static char *cdtext_dup(cdtext_t *cdt, cdtext_field_t field, track_t track)
{
    const char *s = cdtext_get_const(cdt, field, track);
    return s && s[0] ? av_strdup(s) : NULL;
}

void ad_fill_cdtext(ad_ctx *ctx)
{
    cdtext_t *cdt = cdio_get_cdtext(ctx->cdio);
    if (!cdt)
        return;

    ctx->cdtext_title = cdtext_dup(cdt, CDTEXT_FIELD_TITLE, 0);
    ctx->cdtext_performer = cdtext_dup(cdt, CDTEXT_FIELD_PERFORMER, 0);
    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        t->cdtext_title = cdtext_dup(cdt, CDTEXT_FIELD_TITLE, t->cd_track_number);
        t->cdtext_performer = cdtext_dup(cdt, CDTEXT_FIELD_PERFORMER, t->cd_track_number);
    }
}

void track_read_extra(ad_ctx *ctx, ad_track *t)
{
    if (!t->track_is_data) {
        /* ISRC code */
        if (!ctx->disregard_cd_isrc && (ctx->rcap & CDIO_DRIVE_CAP_READ_ISRC) && !t->disc_isrc) {
            const char *isrc_str = cdio_get_track_isrc(ctx->cdio, t->cd_track_number);
            if (isrc_str) {
                if (crip_code_is_set(isrc_str))
                    t->disc_isrc = av_strdup(isrc_str);
                else
                    ctx->disregard_cd_isrc = 1;
                cdio_free((void *)isrc_str);
            } else {
                ctx->disregard_cd_isrc = 1;
            }
        }

        /* TOC preemphasis flag*/
        t->preemphasis = cdio_cddap_track_preemp(ctx->drive, t->cd_track_number);

        /* Subcode preemphasis flag. The subchannel is given for wherever the
         * drive last read, so read from inside the track first, and only
         * take it if it's this track's. */
        if (!t->preemphasis && (ctx->rcap & CDIO_DRIVE_CAP_READ_ISRC)) {
            uint8_t frame[CDIO_CD_FRAMESIZE_RAW];
            cdio_subchannel_t subchannel_data = { 0 };
            lsn_t lsn = cdio_get_track_lsn(ctx->cdio, t->cd_track_number) + 75;
            driver_return_code_t ret = cdio_read_audio_sectors(ctx->cdio, frame, lsn, 1);
            if (ret == DRIVER_OP_SUCCESS)
                ret = cdio_audio_read_subchannel(ctx->cdio, &subchannel_data);
            if (ret != DRIVER_OP_SUCCESS) {
                ad_log(ctx, "Unable to read track %i subchannel info!\n", t->number);
            } else if (subchannel_data.track == t->cd_track_number ||
                       subchannel_data.track == cdio_to_bcd8(t->cd_track_number)) {
                t->preemphasis = t->preemphasis_in_subcode = subchannel_data.control & 0x01;
            }
        }
    }
}

int ad_disc_info_read(const char *dev_path, ad_disc_info *info,
                      char *err, size_t err_len)
{
    memset(info, 0, sizeof(*info));

    ad_ctx *ctx = av_mallocz(sizeof(*ctx));
    if (!ctx)
        return AVERROR(ENOMEM);

    ctx->settings.dev_path = (char *)dev_path;
    ctx->settings.paranoia_level = 0;

    int ret = ad_disc_open(ctx);
    if (ret < 0) {
        snprintf(err, err_len, "no readable audio disc in %s", dev_path);
        av_free(ctx);
        return ret;
    }

    cdio_hwinfo_t hw;
    if (cdio_get_hwinfo(ctx->cdio, &hw)) {
        av_strlcpy(info->vendor, hw.psz_vendor, sizeof(info->vendor));
        av_strlcpy(info->model, hw.psz_model, sizeof(info->model));
        av_strlcpy(info->revision, hw.psz_revision, sizeof(info->revision));
    }

    crip_fill_mcn(ctx);
    crip_fill_discid(ctx);
    ad_fill_cdtext(ctx);

    info->nb_tracks = ctx->nb_cd_tracks;
    info->first_track = ctx->tracks[0].number;
    info->leadout_lsn = ctx->end_lsn + 1;
    info->id_leadout_lsn = ctx->id_leadout_lsn;
    for (int i = 0; i < ctx->nb_cd_tracks && i < 100; i++) {
        ad_track *t = &ctx->tracks[i];
        ad_disc_track *d = &info->tracks[i];
        d->number = t->number;
        d->is_data = t->track_is_data;
        d->data_mode = t->data_mode;
        d->pregap_lsn = t->pregap_lsn == CDIO_INVALID_LSN ? -1 : t->pregap_lsn;
        d->start_lsn = t->start_lsn;
        d->end_lsn = t->end_lsn;
        d->preemphasis = t->track_is_data ? 0 :
                         cdio_cddap_track_preemp(ctx->drive, t->cd_track_number);
        d->title = t->cdtext_title;
        d->performer = t->cdtext_performer;
        t->cdtext_title = t->cdtext_performer = NULL;
    }
    info->title = ctx->cdtext_title;
    info->performer = ctx->cdtext_performer;
    ctx->cdtext_title = ctx->cdtext_performer = NULL;

    const char *v;
    if ((v = dict_get(ctx->meta, "disc_mcn")))
        av_strlcpy(info->mcn, v, sizeof(info->mcn));
    if ((v = dict_get(ctx->meta, "musicbrainz_discid")))
        av_strlcpy(info->discid, v, sizeof(info->discid));
    if ((v = dict_get(ctx->meta, "cddb")))
        av_strlcpy(info->cddb, v, sizeof(info->cddb));
    info->toc_url = ctx->mb_submission_url;
    ctx->mb_submission_url = NULL;
    if (info->toc_url) {
        /* "first+last+leadout+offsets..." from the attach URL, spaced */
        const char *s = strstr(info->toc_url, "toc=");
        if (s) {
            s += 4;
            size_t n = strcspn(s, "&");
            if (n >= sizeof(info->toc))
                n = sizeof(info->toc) - 1;
            memcpy(info->toc, s, n);
            info->toc[n] = '\0';
            for (char *p = info->toc; *p; p++)
                if (*p == '+')
                    *p = ' ';
        }
    }

    info->audio_tracks = crip_get_accurip_ids(ctx, &info->ar_id1, &info->ar_id2,
                                              &info->ar_cddb);

    av_dict_free(&ctx->meta);
    ad_disc_close(ctx);
    av_free(ctx);
    return 0;
}

void ad_disc_info_free(ad_disc_info *info)
{
    for (int i = 0; i < info->nb_tracks && i < 100; i++) {
        av_freep(&info->tracks[i].title);
        av_freep(&info->tracks[i].performer);
    }
    av_freep(&info->title);
    av_freep(&info->performer);
    av_freep(&info->toc_url);
}

int ad_disc_audio_lengths(const ad_disc_info *info, int *lengths_ms, int max)
{
    int n = 0;
    int last_audio = -1;
    for (int i = 0; i < info->nb_tracks; i++)
        if (!info->tracks[i].is_data)
            last_audio = i;

    for (int i = 0; i <= last_audio && n < max; i++) {
        if (info->tracks[i].is_data)
            continue;
        int32_t end = (i == last_audio) ? info->id_leadout_lsn :
                                          info->tracks[i + 1].start_lsn;
        int64_t frames = end - info->tracks[i].start_lsn;
        lengths_ms[n++] = (int)(frames * 1000 / 75);
    }
    return n;
}
