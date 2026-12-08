/*
 * This file is part of audiodump.
 *
 * Unit tests for what can be wrong without a drive: the layout of tracks,
 * gaps and offsets, the checksums, fitting a release to a disc, the tags
 * written, and naming. Disc images stand in for discs.
 *
 * Usage: unit <fixtures-dir> <scratch-dir>
 *
 * The expected layouts are cyanrip's (from its logs of these images); the
 * expected checksums come from an independent implementation (zlib's CRC-32
 * and AccurateRip's published algorithm, in Python) over the image's PCM.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <jansson.h>
#include <libavutil/avstring.h>
#include <libavutil/mem.h>

#include "audiodump.h"
#include "checksums.h"
#include "layout.h"
#include "naming.h"
#include "release.h"
#include "rip.h"
#include "tags.h"
#include "util.h"

static const char *fixtures, *scratch;
static int fails, checks;

#define CHECK(cond, ...) do {                                   \
        checks++;                                               \
        if (!(cond)) {                                          \
            fails++;                                            \
            printf("FAIL %s:%d: ", __func__, __LINE__);         \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
        }                                                       \
    } while (0)

#define CHECK_STR(got, want) do {                                         \
        const char *g_ = (got), *w_ = (want);                             \
        CHECK((!g_ && !w_) || (g_ && w_ && !strcmp(g_, w_)),              \
              "%s: \"%s\", wanted \"%s\"", #got, g_ ? g_ : "(null)",      \
              w_ ? w_ : "(null)");                                        \
    } while (0)

/* libcdio pairs a .cue with the .bin of its own name, so images are staged
 * in the scratch folder */
static void stage(const char *cue, const char *bin_from)
{
    char *src = av_asprintf("%s/%s.cue", fixtures, cue);
    char *dst = av_asprintf("%s/%s.cue", scratch, cue);
    size_t size;
    char *data = ad_read_file(src, &size);
    FILE *f = fopen(dst, "wb");
    if (!data || !f) {
        fprintf(stderr, "cannot stage %s\n", cue);
        exit(2);
    }
    fwrite(data, 1, size, f);
    fclose(f);
    av_free(data);
    av_free(src);
    av_free(dst);

    char *bin = av_asprintf("%s/%s.bin", scratch, cue);
    char *from = av_asprintf("%s/%s", fixtures, bin_from);
    unlink(bin);
    if (symlink(from, bin) < 0) {
        fprintf(stderr, "cannot link %s\n", bin);
        exit(2);
    }
    av_free(bin);
    av_free(from);
}

typedef struct Prep {
    int offset;
    const char *pregap;      /* "2=merge,1=track" */
    const ad_release *release;
    int medium;
    const char *pattern;
} Prep;

static ad_ctx *prepare(const char *cue, const Prep *p)
{
    ad_rip_opts o = { 0 };
    ad_settings_default(&o.settings);
    char *dev = av_asprintf("%s/%s.cue", scratch, cue);
    char *folder = av_asprintf("%s/out", scratch);
    o.settings.dev_path = dev;
    o.settings.folder = folder;
    o.settings.pattern = (char *)(p && p->pattern ? p->pattern : "{track}");
    o.settings.disable_accurip = 1;
    o.settings.disable_coverart = 1;
    o.settings.paranoia_level = 0;
    o.settings.offset = p ? p->offset : 0;
    o.settings.offset_set = 1;
    if (p && p->pregap) {
        char *copy = av_strdup(p->pregap), *save = NULL;
        for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            int n = atoi(t);
            o.settings.pregap_action[n - 1] = ad_pregap_action_parse(strchr(t, '=') + 1);
        }
        av_free(copy);
    }
    if (p) {
        o.release = p->release;
        o.medium = p->medium;
    }

    ad_ctx *ctx = NULL;
    int ret = ad_rip_prepare(&o, NULL, NULL, &ctx);
    av_free(dev);
    av_free(folder);
    if (ret < 0) {
        printf("FAIL: could not prepare %s\n", cue);
        fails++;
        ad_rip_free(&ctx);
        return NULL;
    }
    return ctx;
}

/* ------------------------------------------------------------------------ */

typedef struct LayoutRow {
    int number;
    int pregap_lsn;  /* -1: none */
    int start_lsn, end_lsn;
    int frames;
    int samples;
} LayoutRow;

static void check_layout(const char *name, const char *cue, const Prep *p,
                         const LayoutRow *rows, int nb)
{
    ad_ctx *ctx = prepare(cue, p);
    if (!ctx)
        return;
    CHECK(ctx->nb_tracks == nb, "%s: %d tracks, wanted %d", name, ctx->nb_tracks, nb);
    for (int i = 0; i < nb && i < ctx->nb_tracks; i++) {
        const ad_track *t = &ctx->tracks[i];
        const LayoutRow *r = &rows[i];
        int pregap = t->pregap_lsn == CDIO_INVALID_LSN ? -1 : t->pregap_lsn;
        CHECK(t->number == r->number && pregap == r->pregap_lsn &&
              t->start_lsn == r->start_lsn && t->end_lsn == r->end_lsn &&
              t->end_lsn - t->start_lsn + 1 == r->frames && (int)t->nb_samples == r->samples,
              "%s, track %d: number %d pregap %d start %d end %d samples %zu, "
              "wanted %d %d %d %d %d", name, i + 1, t->number, pregap, t->start_lsn,
              t->end_lsn, t->nb_samples, r->number, r->pregap_lsn, r->start_lsn,
              r->end_lsn, r->samples);
    }
    ad_rip_free(&ctx);
}

static void test_layout(void)
{
    static const LayoutRow basic[] = {
        { 1, -1, 0, 299, 300, 176400 },
        { 2, -1, 300, 599, 300, 176400 },
    };
    check_layout("basic", "basic", NULL, basic, 2);

    /* A track 1 pregap (hidden audio before it) is dropped by default; track
     * 2's goes to the end of track 1 */
    static const LayoutRow pregap[] = {
        { 1, 0, 150, 374, 225, 132300 },
        { 2, 300, 375, 524, 150, 88200 },
        { 3, -1, 525, 599, 75, 44100 },
    };
    check_layout("pregap", "pregap", NULL, pregap, 3);

    static const LayoutRow merge[] = {
        { 1, 0, 150, 299, 150, 88200 },
        { 2, 300, 300, 524, 225, 132300 },
        { 3, -1, 525, 599, 75, 44100 },
    };
    check_layout("pregap merge", "pregap", &(Prep){ .pregap = "2=merge" }, merge, 3);

    static const LayoutRow drop[] = {
        { 1, 0, 150, 299, 150, 88200 },
        { 2, 300, 375, 524, 150, 88200 },
        { 3, -1, 525, 599, 75, 44100 },
    };
    check_layout("pregap drop", "pregap", &(Prep){ .pregap = "2=drop" }, drop, 3);

    /* Pregaps as tracks of their own: the hidden track becomes track 0 */
    static const LayoutRow track[] = {
        { 0, -1, 0, 149, 150, 88200 },
        { 1, -1, 150, 299, 150, 88200 },
        { 2, -1, 300, 374, 75, 44100 },
        { 3, -1, 375, 524, 150, 88200 },
        { 4, -1, 525, 599, 75, 44100 },
    };
    check_layout("pregap track", "pregap", &(Prep){ .pregap = "1=track,2=track" }, track, 5);

    /* A data track at the end, behind a pregap */
    static const LayoutRow trailing[] = {
        { 1, -1, 0, 149, 150, 88200 },
        { 2, -1, 150, 299, 150, 88200 },
        { 3, 300, 375, 524, 150, 0 }, /* Data: no samples */
    };
    ad_ctx *ctx = prepare("trailing", NULL);
    if (ctx) {
        int audio = 0;
        for (int i = 0; i < ctx->nb_tracks; i++)
            audio += !ctx->tracks[i].track_is_data;
        CHECK(audio == 2 && ctx->nb_tracks == 3 && ctx->tracks[2].track_is_data,
              "trailing: %d tracks, %d audio", ctx->nb_tracks, audio);
        ad_rip_free(&ctx);
    }
    check_layout("trailing", "trailing", NULL, trailing, 3);

    /* Offsets: what is read around the tracks moves, in whole frames and a
     * partial one; whole frames past the first move the LSNs read from (the
     * log gives the unmoved ones). These are cyanrip's numbers: a whole
     * frame's offset (588) is even read as a partial frame of 2352 bytes */
    struct {
        int offset;
        int frames1, frames2;
        ptrdiff_t partial;
        int before, after;
        int start1, end2;
    } offs[] = {
        {     0, 300, 300,     0, 0, 0, 0, 599 },
        {    48, 301, 300,   192, 0, 1, 0, 599 },
        {   -48, 300, 301,  -192, 1, 0, 0, 599 },
        {   588, 301, 300,  2352, 0, 1, 0, 599 },
        {   700, 301, 299,   448, 0, 2, 1, 599 },
        { -1300, 298, 301,  -496, 3, 0, 0, 597 },
    };
    for (int i = 0; i < FF_ARRAY_ELEMS(offs); i++) {
        ctx = prepare("basic", &(Prep){ .offset = offs[i].offset });
        if (!ctx)
            continue;
        /* Track 1 is at the disc's start, track 2 at its end */
        const ad_track *t1 = &ctx->tracks[0], *t2 = &ctx->tracks[1];
        CHECK(t1->frames == offs[i].frames1 && t2->frames == offs[i].frames2 &&
              t1->partial_frame_byte_offs == offs[i].partial &&
              t2->partial_frame_byte_offs == offs[i].partial &&
              t1->frames_before_disc_start == offs[i].before &&
              t2->frames_after_disc_end == offs[i].after &&
              !t1->frames_after_disc_end && !t2->frames_before_disc_start &&
              t1->start_lsn == offs[i].start1 && t2->end_lsn == offs[i].end2 &&
              t1->start_lsn_sig == 0 && t2->end_lsn_sig == 599,
              "offset %d: frames %d/%d partial %td/%td before %d after %d LSNs %d..%d",
              offs[i].offset, t1->frames, t2->frames, t1->partial_frame_byte_offs,
              t2->partial_frame_byte_offs, t1->frames_before_disc_start,
              t2->frames_after_disc_end, t1->start_lsn, t2->end_lsn);
        CHECK(ad_offset_frames(offs[i].offset) == offs[i].after - offs[i].before,
              "offset %d: %d frames over or under", offs[i].offset,
              ad_offset_frames(offs[i].offset));
        ad_rip_free(&ctx);
    }
}

/* ------------------------------------------------------------------------ */

static void test_checksums(void)
{
    char *path = av_asprintf("%s/cdda.bin", fixtures);
    size_t size;
    uint8_t *pcm = (uint8_t *)ad_read_file(path, &size);
    av_free(path);
    CHECK(pcm && size == 600 * CDIO_CD_FRAMESIZE_RAW, "cdda.bin: %zu bytes", size);
    if (!pcm)
        return;

    ad_ctx *ctx = prepare("basic", NULL);
    if (!ctx) {
        av_free(pcm);
        return;
    }

    static const uint32_t want[2][3] = {
        { 0x77C2791A, 0x9B499B5B, 0x6ED38802 },
        { 0x48CC00A2, 0x0C111C82, 0xCF54C1AD },
    };
    for (int i = 0; i < 2; i++) {
        ad_track *t = &ctx->tracks[i];
        cyanrip_checksum_ctx s;
        crip_init_checksum_ctx(ctx, &s, t);
        /* Fed in uneven pieces, as a rip with an offset would */
        const uint8_t *data = pcm + t->start_lsn * CDIO_CD_FRAMESIZE_RAW;
        int left = t->nb_samples * 4, piece = 1000;
        while (left > 0) {
            int n = FFMIN(piece, left);
            crip_process_checksums(&s, data, n);
            data += n;
            left -= n;
            piece = piece == 1000 ? 2352 * 3 + 4 : 1000;
        }
        crip_finalize_checksums(&s, t);
        CHECK(t->eac_crc == want[i][0] && t->acurip_checksum_v1 == want[i][1] &&
              t->acurip_checksum_v2 == want[i][2],
              "track %d: EAC %08X AR v1 %08X v2 %08X, wanted %08X %08X %08X", i + 1,
              t->eac_crc, t->acurip_checksum_v1, t->acurip_checksum_v2,
              want[i][0], want[i][1], want[i][2]);
    }
    ad_rip_free(&ctx);
    av_free(pcm);
}

/* ------------------------------------------------------------------------ */

static ad_release *make_release(int nb_media, const int *tracks_per_medium,
                                const int lengths[][8])
{
    ad_release *r = av_mallocz(sizeof(*r));
    r->id = av_strdup("00000000-0000-0000-0000-000000000000");
    r->title = av_strdup("Made up");
    r->media = av_calloc(nb_media, sizeof(*r->media));
    r->nb_media = nb_media;
    for (int m = 0; m < nb_media; m++) {
        ad_medium *md = &r->media[m];
        md->position = m + 1;
        md->format = av_strdup("Digital Media");
        md->nb_tracks = tracks_per_medium[m];
        md->tracks = av_calloc(md->nb_tracks, sizeof(*md->tracks));
        for (int i = 0; i < md->nb_tracks; i++) {
            md->tracks[i].position = i + 1;
            md->tracks[i].title = av_asprintf("Track %d", i + 1);
            md->tracks[i].length_ms = lengths[m][i];
        }
    }
    return r;
}

static void test_fit(void)
{
    const int disc[3] = { 180000, 240000, 200000 };
    ad_fit *fits = NULL;
    int nb = 0;

    /* Exact, a little off, too far off */
    struct { int delta; int fits; } cases[] = {
        { 0, 1 }, { 1999, 1 }, { -1999, 1 }, { 2001, 0 }, { -2500, 0 },
    };
    for (int i = 0; i < FF_ARRAY_ELEMS(cases); i++) {
        int n[] = { 3 };
        int l[1][8] = { { 180000, 240000 + cases[i].delta, 200000 } };
        ad_release *r = make_release(1, n, l);
        ad_release_fit(r, "x", disc, 3, &fits, &nb);
        CHECK(nb == 1 && fits[0].fits == cases[i].fits && fits[0].count_matches &&
              fits[0].max_delta_ms == abs(cases[i].delta),
              "%+d ms: fits %d, max off %d (%s)", cases[i].delta, fits[0].fits,
              fits[0].max_delta_ms, fits[0].note);
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }

    /* Another track count never fits */
    {
        int n[] = { 4 };
        int l[1][8] = { { 180000, 240000, 200000, 100000 } };
        ad_release *r = make_release(1, n, l);
        ad_release_fit(r, "x", disc, 3, &fits, &nb);
        CHECK(!fits[0].fits && !fits[0].count_matches, "4 tracks: %s", fits[0].note);
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }

    /* No lengths: fits on the count, and says so */
    {
        int n[] = { 3 };
        int l[1][8] = { { 0 } };
        ad_release *r = make_release(1, n, l);
        ad_release_fit(r, "x", disc, 3, &fits, &nb);
        CHECK(fits[0].fits && fits[0].lengths_known == 0 && fits[0].lengths_missing == 3 &&
              strstr(fits[0].note, "track count alone"), "no lengths: %s", fits[0].note);
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }

    /* Some lengths: the known ones must fit */
    {
        int n[] = { 3 };
        int l[1][8] = { { 180500, 0, 200000 } };
        ad_release *r = make_release(1, n, l);
        ad_release_fit(r, "x", disc, 3, &fits, &nb);
        CHECK(fits[0].fits && fits[0].lengths_known == 2 && fits[0].lengths_missing == 1,
              "some lengths: %s", fits[0].note);
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }

    /* The disc ID skips the lengths */
    {
        int n[] = { 3 };
        int l[1][8] = { { 1000, 1000, 1000 } };
        ad_release *r = make_release(1, n, l);
        ad_strv_add(&r->media[0].discids, &r->media[0].nb_discids, "abc-");
        ad_release_fit(r, "abc-", disc, 3, &fits, &nb);
        CHECK(fits[0].fits && fits[0].discid_match, "disc ID: %s", fits[0].note);
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }

    /* Three media: the one that fits comes first, then the closest */
    {
        int n[] = { 3, 3, 4 };
        int l[3][8] = {
            { 180000, 245000, 200000 },
            { 180100, 240200, 199900 },
            { 180000, 240000, 200000, 5000 },
        };
        ad_release *r = make_release(3, n, l);
        ad_release_fit(r, "x", disc, 3, &fits, &nb);
        CHECK(nb == 3 && fits[0].medium == 2 && fits[0].fits && !fits[1].fits &&
              fits[1].medium == 1 && fits[2].medium == 3,
              "three media: %d first (%s), then %d, %d", fits[0].medium, fits[0].note,
              nb > 1 ? fits[1].medium : 0, nb > 2 ? fits[2].medium : 0);
        ad_fit one;
        CHECK(ad_release_fit_medium(r, 3, "x", disc, 3, &one) == 0 && !one.fits,
              "medium 3 alone fits");
        av_free(one.tracks);
        CHECK(ad_release_fit_medium(r, 4, "x", disc, 3, &one) < 0, "a 4th medium");
        ad_fits_free(&fits, &nb);
        ad_release_free(&r);
    }
}

/* ------------------------------------------------------------------------ */

static ad_release *load_release(int media)
{
    char *path = av_asprintf("%s/mb_doh_ep.json", fixtures);
    json_error_t err;
    json_t *j = json_load_file(path, 0, &err);
    av_free(path);
    if (!j) {
        printf("FAIL: mb_doh_ep.json: %s\n", err.text);
        fails++;
        return NULL;
    }
    /* More media, as a multi-disc release */
    json_t *arr = json_object_get(j, "media");
    for (int m = 2; m <= media; m++) {
        json_t *copy = json_deep_copy(json_array_get(arr, 0));
        json_object_set_new(copy, "position", json_integer(m));
        json_array_append_new(arr, copy);
    }
    ad_release *r = NULL;
    if (ad_release_from_json(j, &r) < 0) {
        printf("FAIL: mb_doh_ep.json is not a release\n");
        fails++;
    }
    json_decref(j);
    return r;
}

static void test_tags(void)
{
    ad_release *r = load_release(1);
    if (!r)
        return;
    CHECK_STR(r->id, "8c4249aa-4abf-4d42-9d4e-dd106419cfaa");
    CHECK(r->nb_media == 1 && r->media[0].nb_tracks == 2, "media");

    ad_ctx *ctx = prepare("basic", &(Prep){ .release = r, .medium = 1 });
    if (ctx) {
        AVDictionary *tags = NULL;
        ad_tags_for_track(ctx, &ctx->tracks[0], &tags);
        CHECK_STR(dict_get(tags, "TITLE"), "You My Glimmering Satellite");
        CHECK_STR(dict_get(tags, "ARTIST"), "Super Science");
        CHECK_STR(dict_get(tags, "ALBUM"), "Doh EP");
        CHECK_STR(dict_get(tags, "ALBUMARTIST"), "Super Science");
        CHECK_STR(dict_get(tags, "TRACKNUMBER"), "1");
        CHECK_STR(dict_get(tags, "TRACKTOTAL"), "2");
        CHECK_STR(dict_get(tags, "TOTALTRACKS"), "2");
        CHECK_STR(dict_get(tags, "DISCNUMBER"), "1");
        CHECK_STR(dict_get(tags, "DISCTOTAL"), "1");
        CHECK_STR(dict_get(tags, "DATE"), "2002-11-08");
        CHECK_STR(dict_get(tags, "ORIGINALDATE"), "2002-11-08");
        CHECK_STR(dict_get(tags, "LABEL"), "Monotonik");
        CHECK_STR(dict_get(tags, "CATALOGNUMBER"), "mtk.mp3.093");
        CHECK_STR(dict_get(tags, "MEDIA"), "Digital Media");
        CHECK_STR(dict_get(tags, "RELEASETYPE"), "ep");
        CHECK_STR(dict_get(tags, "RELEASESTATUS"), "Official");
        CHECK_STR(dict_get(tags, "RELEASECOUNTRY"), "US");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_ALBUMID"), "8c4249aa-4abf-4d42-9d4e-dd106419cfaa");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_RELEASEGROUPID"), "96f23abf-3ec9-3f5d-87c7-32bbed79a89d");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_TRACKID"), "3783e64c-5b49-484b-a050-6941c19225ee");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_RELEASETRACKID"), "d2e64184-0814-3557-a57f-8573ae0de728");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_ARTISTID"), "cf4c1816-60a1-42b7-b6d0-2157f7b1cbaa");
        CHECK_STR(dict_get(tags, "MUSICBRAINZ_ALBUMARTISTID"), "cf4c1816-60a1-42b7-b6d0-2157f7b1cbaa");
        /* Facts of the rip go to the log, not the tags */
        CHECK(!dict_get(tags, "comment") && !dict_get(tags, "COMMENT") &&
              !dict_get(tags, "DISCID") && !dict_get(tags, "MUSICBRAINZ_DISCID"),
              "rip facts in the tags");
        av_dict_free(&tags);

        ad_tags_for_track(ctx, &ctx->tracks[1], &tags);
        CHECK_STR(dict_get(tags, "TITLE"), "Samuel Crystal Bloom");
        CHECK_STR(dict_get(tags, "TRACKNUMBER"), "2");
        av_dict_free(&tags);
        CHECK(strstr(ctx->fit_note, "does not fit"), "fit note: %s", ctx->fit_note);
        ad_rip_free(&ctx);
    }
    ad_release_free(&r);

    /* Untagged: the placeholders the log and .cue keep stay out of the tags */
    ctx = prepare("basic", NULL);
    if (ctx) {
        AVDictionary *tags = NULL;
        ad_tags_for_track(ctx, &ctx->tracks[0], &tags);
        CHECK(!dict_get(tags, "ALBUM") && !dict_get(tags, "TITLE"),
              "placeholders tagged: album \"%s\" title \"%s\"",
              dict_get(tags, "ALBUM"), dict_get(tags, "TITLE"));
        CHECK_STR(dict_get(tags, "TRACKNUMBER"), "1");
        CHECK_STR(dict_get(ctx->meta, "album"), "Unknown disc (ONPX)");
        av_dict_free(&tags);
        ad_rip_free(&ctx);
    }
}

/* ------------------------------------------------------------------------ */

static const char *rel_path(const char *path)
{
    static char buf[1024];
    size_t l = strlen(scratch) + strlen("/out/");
    av_strlcpy(buf, strlen(path) > l ? path + l : path, sizeof(buf));
    return buf;
}

static void test_naming(void)
{
    char err[256];
    CHECK(ad_pattern_check(AD_DEFAULT_PATTERN, err, sizeof(err)) == 0, "default: %s", err);
    CHECK(ad_pattern_check("{album}/{track", err, sizeof(err)) < 0, "unclosed brace passes");
    CHECK(ad_pattern_check("{nosuchkey}", err, sizeof(err)) < 0, "unknown key passes");
    CHECK(ad_pattern_check("{album}/", err, sizeof(err)) < 0, "no file name passes");
    CHECK(ad_pattern_check("{ (disc) }{track}", err, sizeof(err)) == 0, "conditional: %s", err);

    char *s = ad_sanitize("AC/DC: \"Live\" <1991>?", 0);
    CHECK_STR(s, "AC∕DC∶ “Live” ‹1991›？");
    av_free(s);

    ad_release *r = load_release(1);
    ad_ctx *ctx = r ? prepare("basic", &(Prep){ .release = r, .medium = 1,
                                                .pattern = AD_DEFAULT_PATTERN }) : NULL;
    if (ctx) {
        /* One disc: no disc number, in the folder or the file */
        CHECK_STR(rel_path(ctx->tracks[0].path), "Super Science/Doh EP/1 - You My Glimmering Satellite.flac");
        CHECK_STR(rel_path(ctx->log_path), "Super Science/Doh EP/Doh EP.log");
        CHECK_STR(rel_path(ctx->cue_path), "Super Science/Doh EP/Doh EP.cue");
        CHECK_STR(rel_path(ctx->cover_path), "Super Science/Doh EP/cover.jpg");
        ad_rip_free(&ctx);
    }
    ad_release_free(&r);

    r = load_release(3);
    ctx = r ? prepare("basic", &(Prep){ .release = r, .medium = 2,
                                        .pattern = AD_DEFAULT_PATTERN }) : NULL;
    if (ctx) {
        CHECK_STR(rel_path(ctx->tracks[1].path), "Super Science/Doh EP (2)/2.2 - Samuel Crystal Bloom.flac");
        CHECK_STR(rel_path(ctx->log_path), "Super Science/Doh EP (2)/Doh EP (2).log");
        ad_rip_free(&ctx);
    }
    ad_release_free(&r);

    /* Untagged, and cyanrip's padding when there are more than 9 tracks */
    ctx = prepare("basic", &(Prep){ .pattern = AD_DEFAULT_PATTERN });
    if (ctx) {
        CHECK_STR(rel_path(ctx->tracks[0].path), "Unknown artist/Unknown disc (ONPX)/1 - Unknown track.flac");
        ctx->nb_tracks = 12;
        av_dict_set(&ctx->tracks[0].meta, "title", "A: B", 0);
        ad_build_paths(ctx);
        ctx->nb_tracks = 2;
        CHECK_STR(rel_path(ctx->tracks[0].path), "Unknown artist/Unknown disc (ONPX)/01 - A∶ B.flac");
        ad_rip_free(&ctx);
    }

    /* Spaces left by empty conditionals go */
    ctx = prepare("basic", &(Prep){ .pattern = "{album} {(year)}/{track} {- title}" });
    if (ctx) {
        CHECK_STR(rel_path(ctx->tracks[0].path), "Unknown disc (ONPX)/1 - Unknown track.flac");
        av_dict_set(&ctx->meta, "date", "1999-01-01", 0);
        av_dict_set(&ctx->tracks[0].meta, "title", "", 0);
        ad_build_paths(ctx);
        CHECK_STR(rel_path(ctx->folder_path), "Unknown disc (ONPX) (1999)");
        ad_rip_free(&ctx);
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <fixtures-dir> <scratch-dir>\n", argv[0]);
        return 2;
    }
    mkdir(argv[2], 0700);
    static char fix_abs[4096], scratch_abs[4096];
    if (!realpath(argv[1], fix_abs) || !realpath(argv[2], scratch_abs)) {
        fprintf(stderr, "%s or %s does not exist\n", argv[1], argv[2]);
        return 2;
    }
    fixtures = fix_abs;
    scratch = scratch_abs;
    setenv("AUDIODUMP_CONFIG_DIR", scratch, 1);
    av_log_set_level(AV_LOG_QUIET);

    stage("basic", "cdda.bin");
    stage("pregap", "cdda.bin");
    stage("trailing", "trailing.bin");

    test_layout();
    test_checksums();
    test_fit();
    test_tags();
    test_naming();

    printf("%d of %d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
