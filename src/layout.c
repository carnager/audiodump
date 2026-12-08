/*
 * This file is part of audiodump.
 *
 * Ported literally from cyanrip's cyanrip_main.c
 * (https://github.com/cyanreg/cyanrip), Copyright (C) cyanrip's authors,
 * LGPL-2.1-or-later. Only the logging changed: it is noted, not printed.
 */

#include "layout.h"

int ad_offset_frames(int offset)
{
    return (offset < 0 ? -1 : 1) *
           (int)ceilf(abs(offset) / (float)(CDIO_CD_FRAMESIZE_RAW >> 2));
}

static ad_gap_note *note(ad_ctx *ctx, enum ad_gap_kind kind, int frames)
{
    static ad_gap_note dummy;
    if (ctx->nb_gaps >= FF_ARRAY_ELEMS(ctx->gaps))
        return &dummy;
    ad_gap_note *g = &ctx->gaps[ctx->nb_gaps++];
    memset(g, 0, sizeof(*g));
    g->kind = kind;
    g->frames = frames;
    g->other = -1;
    return g;
}

static void setup_track_lsn(ad_ctx *ctx, ad_track *t)
{
    lsn_t first_frame = t->start_lsn;
    lsn_t last_frame  = t->end_lsn;

    /* Duration doesn't depend on adjustments we make to frames */
    int frames = last_frame - first_frame + 1;

    t->nb_samples = frames*(CDIO_CD_FRAMESIZE_RAW >> 2);

    /* Move the seek position coarsely */
    const int extra_frames = ctx->settings.over_under_read_frames;
    int sign = (extra_frames < 0) ? -1 : ((extra_frames > 0) ? +1 : 0);
    first_frame += sign*FFMAX(FFABS(extra_frames) - 1, 0);
    last_frame += sign*FFMAX(FFABS(extra_frames) - 1, 0);

    /* Bump the lower/higher frame in the offset direction */
    first_frame -= sign < 0;
    last_frame  += sign > 0;

    /* Don't read into the lead in/out */
    if (!ctx->settings.overread_leadinout) {
        t->frames_before_disc_start = FFMAX(ctx->start_lsn - first_frame, 0);
        t->frames_after_disc_end = FFMAX(last_frame - ctx->end_lsn, 0);

        first_frame += t->frames_before_disc_start;
        last_frame  -= t->frames_after_disc_end;
    } else {
        t->frames_before_disc_start = 0;
        t->frames_after_disc_end = 0;
    }

    /* Offset accounted start/end sectors */
    t->start_lsn = first_frame;
    t->end_lsn = last_frame;
    t->frames = last_frame - first_frame + 1;

    /* Last/first frame partial offset */
    ptrdiff_t offs = ctx->settings.offset*4;
    offs -= sign*FFMAX(FFABS(extra_frames) - 1, 0)*CDIO_CD_FRAMESIZE_RAW;

    t->partial_frame_byte_offs = offs;
}

void ad_layout_tracks(ad_ctx *ctx)
{
    ad_gap_note *g;

    ctx->nb_gaps = 0;

    /* Before pregap */
    if (ctx->tracks[0].pregap_lsn != CDIO_INVALID_LSN &&
        ctx->tracks[0].pregap_lsn > ctx->start_lsn) {
        note(ctx, AD_GAP_LEADIN_BEFORE_PREGAP,
             ctx->tracks[0].pregap_lsn - ctx->start_lsn);

        ctx->tracks[0].pregap_lsn = ctx->start_lsn;
    } else if (ctx->tracks[0].pregap_lsn == CDIO_INVALID_LSN &&
               ctx->tracks[0].start_lsn > ctx->start_lsn) {
        note(ctx, AD_GAP_LEADIN_UNMARKED,
             ctx->tracks[0].start_lsn - ctx->start_lsn);

        ctx->tracks[0].pregap_lsn = ctx->start_lsn;
    }

    /* Pregaps */
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *ct = &ctx->tracks[i - 0];
        ad_track *lt = i ? &ctx->tracks[i - 1] : NULL;

        if (ct->pregap_lsn == CDIO_INVALID_LSN)
            continue;

        g = note(ctx, AD_GAP_PREGAP, ct->start_lsn - ct->pregap_lsn);
        g->track = ct->number;
        g->action = ctx->settings.pregap_action[ct->number - 1];
        g->other = lt ? lt->number : -1;

        switch (ctx->settings.pregap_action[ct->number - 1]) {
        case AD_PREGAP_DEFAULT:
            if (!lt)
                ct->dropped_pregap_start = ct->pregap_lsn;
            break;
        case AD_PREGAP_DROP:
            ct->dropped_pregap_start = ct->pregap_lsn;
            if (lt)
                lt->end_lsn = ct->pregap_lsn - 1;
            break;
        case AD_PREGAP_MERGE:
            ct->merged_pregap_end = ct->start_lsn;
            ct->start_lsn = ct->pregap_lsn;
            if (lt)
                lt->end_lsn = ct->pregap_lsn - 1;
            break;
        case AD_PREGAP_TRACK:
            g->new_number = lt ? ct->number : ct->number - 1;

            /* The first track's pregap gets the number before it, others
             * push the numbers up */
            if (lt) {
                lt->end_lsn = ct->pregap_lsn - 1;
                for (int j = i; j < ctx->nb_tracks; j++)
                    ctx->tracks[j].number++;
            }

            memmove(&ctx->tracks[i + 1], &ctx->tracks[i],
                    sizeof(ad_track)*(ctx->nb_tracks - i));

            ct = &ctx->tracks[i + 1];

            ctx->nb_tracks++;
            ad_track *nt = &ctx->tracks[i];

            memset(nt, 0, sizeof(*nt));

            nt->number = ct->number - 1;
            nt->pregap_lsn = CDIO_INVALID_LSN;
            nt->dropped_pregap_start = CDIO_INVALID_LSN;
            nt->merged_pregap_end = CDIO_INVALID_LSN;
            nt->start_lsn = ct->pregap_lsn;
            nt->end_lsn = ct->start_lsn - 1;
            nt->cd_track_number = ct->cd_track_number;

            ct->pregap_lsn = CDIO_INVALID_LSN;
        }
    }

    /* Between tracks */
    for (int i = 1; i < ctx->nb_tracks; i++) {
        ad_track *ct = &ctx->tracks[i - 0];
        ad_track *lt = &ctx->tracks[i - 1];

        if (ct->start_lsn == (lt->end_lsn + 1))
            continue;

        int discont_frames = ct->start_lsn - lt->end_lsn - 1;

        g = note(ctx, AD_GAP_DISCONTINUITY, discont_frames);
        g->track = ct->number;
        g->other = lt->number;

        if (ctx->settings.pregap_action[ct->number - 1] != AD_PREGAP_DROP) {
            g->padded = 1;
            lt->end_lsn = ct->start_lsn - 1;
        }
    }

    /* After last track */
    ad_track *lt = &ctx->tracks[ctx->nb_tracks - 1];
    if (ctx->end_lsn > lt->end_lsn && !lt->track_is_data) {
        int discont_frames = ctx->end_lsn - lt->end_lsn;
        note(ctx, AD_GAP_LEADOUT, discont_frames);

        lt->end_lsn = ctx->end_lsn;
    }

    /* Finally set up the internals with the set start_lsn/end_lsn */
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];

        /* What the log and CUE sheet report: the files' bounds, with the
         * pregaps handled, but before the offset shifts them */
        t->start_lsn_sig = t->start_lsn;
        t->end_lsn_sig = t->end_lsn;

        if (t->track_is_data)
            t->frames = t->end_lsn - t->start_lsn + 1;
        else
            setup_track_lsn(ctx, t);
    }

    /* Setup next/previous pointers and redo track indices */
    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];

        t->index = i + 1;
        t->pt = i ? &ctx->tracks[i - 1] : NULL;
        t->nt = i != (ctx->nb_tracks - 1) ? &ctx->tracks[i + 1] : NULL;
    }
}
