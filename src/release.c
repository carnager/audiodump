/*
 * This file is part of audiodump.
 *
 * Rewritten in place of cyanrip's musicbrainz.c, on MusicBrainz' JSON web
 * service; what goes into which of cyanrip's keys follows cyanrip.
 */

#include <ctype.h>
#include <libavutil/bprint.h>

#include "release.h"
#include "http.h"
#include "riplog.h"

#define INC "recordings+artist-credits+labels+isrcs+release-groups+media+discids"
/* The discid resource gives the media and their disc IDs by itself, and
 * refuses to be asked for them */
#define INC_DISCID "recordings+artist-credits+labels+isrcs+release-groups"

static char *jstr(json_t *o, const char *key)
{
    json_t *v = json_object_get(o, key);
    const char *s = json_is_string(v) ? json_string_value(v) : NULL;
    return s && s[0] ? av_strdup(s) : NULL;
}

int ad_is_mbid(const char *s)
{
    if (!s || strlen(s) != 36)
        return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-')
                return 0;
        } else if (!isxdigit((unsigned char)s[i])) {
            return 0;
        }
    }
    return 1;
}

/* An artist credit as written, and the IDs of its artists */
static char *read_credit(json_t *credit, char ***ids, int *nb_ids)
{
    if (!json_is_array(credit) || !json_array_size(credit))
        return NULL;

    AVBPrint bp;
    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_UNLIMITED);
    size_t i;
    json_t *c;
    json_array_foreach(credit, i, c) {
        const char *name = json_string_value(json_object_get(c, "name"));
        const char *join = json_string_value(json_object_get(c, "joinphrase"));
        json_t *artist = json_object_get(c, "artist");
        if (!name && artist)
            name = json_string_value(json_object_get(artist, "name"));
        av_bprintf(&bp, "%s%s", name ? name : "", join ? join : "");
        const char *id = artist ? json_string_value(json_object_get(artist, "id")) : NULL;
        if (id && ids)
            ad_strv_add(ids, nb_ids, id);
    }
    char *ret = NULL;
    av_bprint_finalize(&bp, &ret);
    return ret;
}

static void free_track(ad_release_track *t)
{
    av_freep(&t->number);
    av_freep(&t->title);
    av_freep(&t->artist);
    ad_strv_free(&t->artist_ids, &t->nb_artist_ids);
    av_freep(&t->recording_id);
    av_freep(&t->track_id);
    ad_strv_free(&t->isrcs, &t->nb_isrcs);
}

void ad_release_free(ad_release **rp)
{
    ad_release *r = *rp;
    if (!r)
        return;
    for (int i = 0; i < r->nb_media; i++) {
        ad_medium *m = &r->media[i];
        for (int j = 0; j < m->nb_tracks; j++)
            free_track(&m->tracks[j]);
        av_freep(&m->tracks);
        av_freep(&m->format);
        av_freep(&m->title);
        ad_strv_free(&m->discids, &m->nb_discids);
    }
    av_freep(&r->media);
    av_freep(&r->id);
    av_freep(&r->title);
    av_freep(&r->artist);
    ad_strv_free(&r->artist_ids, &r->nb_artist_ids);
    av_freep(&r->date);
    av_freep(&r->country);
    av_freep(&r->status);
    av_freep(&r->barcode);
    av_freep(&r->packaging);
    av_freep(&r->disambiguation);
    av_freep(&r->label);
    av_freep(&r->catalognumber);
    av_freep(&r->rg_id);
    av_freep(&r->type);
    av_freep(&r->original_date);
    av_freep(rp);
}

void ad_releases_free(ad_release ***r, int *nb)
{
    for (int i = 0; *r && i < *nb; i++)
        ad_release_free(&(*r)[i]);
    av_freep(r);
    *nb = 0;
}

int ad_release_from_json(json_t *j, ad_release **out)
{
    if (!json_is_object(j))
        return AVERROR_INVALIDDATA;

    ad_release *r = av_mallocz(sizeof(*r));
    if (!r)
        return AVERROR(ENOMEM);

    r->id = jstr(j, "id");
    r->title = jstr(j, "title");
    r->date = jstr(j, "date");
    r->country = jstr(j, "country");
    r->status = jstr(j, "status");
    r->barcode = jstr(j, "barcode");
    r->packaging = jstr(j, "packaging");
    r->disambiguation = jstr(j, "disambiguation");
    r->artist = read_credit(json_object_get(j, "artist-credit"),
                            &r->artist_ids, &r->nb_artist_ids);

    /* The first label with a name, and the first catalogue number */
    json_t *li = json_object_get(j, "label-info");
    size_t i;
    json_t *l;
    json_array_foreach(li, i, l) {
        if (!r->catalognumber)
            r->catalognumber = jstr(l, "catalog-number");
        if (!r->label && json_object_get(l, "label"))
            r->label = jstr(json_object_get(l, "label"), "name");
    }

    json_t *rg = json_object_get(j, "release-group");
    if (json_is_object(rg)) {
        r->rg_id = jstr(rg, "id");
        r->original_date = jstr(rg, "first-release-date");
        const char *primary = json_string_value(json_object_get(rg, "primary-type"));
        AVBPrint bp;
        av_bprint_init(&bp, 0, AV_BPRINT_SIZE_UNLIMITED);
        if (primary)
            av_bprintf(&bp, "%s", primary);
        json_t *sec = json_object_get(rg, "secondary-types"), *s;
        size_t k;
        json_array_foreach(sec, k, s) {
            if (json_is_string(s))
                av_bprintf(&bp, "%s%s", bp.len ? "; " : "", json_string_value(s));
        }
        for (unsigned c = 0; c < bp.len; c++)
            bp.str[c] = tolower((unsigned char)bp.str[c]);
        if (bp.len)
            av_bprint_finalize(&bp, &r->type);
        else
            av_bprint_finalize(&bp, NULL);
    }

    json_t *media = json_object_get(j, "media");
    r->nb_media = json_is_array(media) ? json_array_size(media) : 0;
    r->media = av_calloc(FFMAX(r->nb_media, 1), sizeof(*r->media));
    if (!r->media) {
        ad_release_free(&r);
        return AVERROR(ENOMEM);
    }

    json_t *mj;
    json_array_foreach(media, i, mj) {
        ad_medium *m = &r->media[i];
        json_t *pos = json_object_get(mj, "position");
        m->position = json_is_integer(pos) ? json_integer_value(pos) : (int)i + 1;
        m->format = jstr(mj, "format");
        m->title = jstr(mj, "title");

        json_t *discs = json_object_get(mj, "discs"), *d;
        size_t k;
        json_array_foreach(discs, k, d) {
            const char *id = json_string_value(json_object_get(d, "id"));
            if (id)
                ad_strv_add(&m->discids, &m->nb_discids, id);
        }

        json_t *tracks = json_object_get(mj, "tracks");
        m->nb_tracks = json_is_array(tracks) ? json_array_size(tracks) : 0;
        m->tracks = av_calloc(FFMAX(m->nb_tracks, 1), sizeof(*m->tracks));
        if (!m->tracks) {
            ad_release_free(&r);
            return AVERROR(ENOMEM);
        }

        json_t *tj;
        json_array_foreach(tracks, k, tj) {
            ad_release_track *t = &m->tracks[k];
            json_t *rec = json_object_get(tj, "recording");
            json_t *p = json_object_get(tj, "position");
            t->position = json_is_integer(p) ? json_integer_value(p) : (int)k + 1;
            t->number = jstr(tj, "number");
            t->track_id = jstr(tj, "id");
            t->title = jstr(tj, "title");
            if (!t->title && rec)
                t->title = jstr(rec, "title");

            json_t *credit = json_object_get(tj, "artist-credit");
            if (!json_is_array(credit) || !json_array_size(credit))
                credit = rec ? json_object_get(rec, "artist-credit") : NULL;
            t->artist = read_credit(credit, &t->artist_ids, &t->nb_artist_ids);
            if (!t->artist) {
                t->artist = r->artist ? av_strdup(r->artist) : NULL;
                for (int a = 0; a < r->nb_artist_ids; a++)
                    ad_strv_add(&t->artist_ids, &t->nb_artist_ids, r->artist_ids[a]);
            }

            json_t *len = json_object_get(tj, "length");
            if (!json_is_integer(len) && rec)
                len = json_object_get(rec, "length");
            t->length_ms = json_is_integer(len) ? json_integer_value(len) : 0;

            if (rec) {
                t->recording_id = jstr(rec, "id");
                json_t *isrcs = json_object_get(rec, "isrcs"), *s;
                size_t q;
                json_array_foreach(isrcs, q, s) {
                    if (json_is_string(s))
                        ad_strv_add(&t->isrcs, &t->nb_isrcs, json_string_value(s));
                }
            }
        }
    }

    *out = r;
    return 0;
}

/* GETs a MusicBrainz resource, retrying when it asks to slow down */
static json_t *mb_get(const char *path, char *err, size_t err_len, long *status)
{
    char *url = av_asprintf("%s/%s%sfmt=json", ad_url_musicbrainz(), path,
                            strchr(path, '?') ? "&" : "?");
    if (!url) {
        snprintf(err, err_len, "out of memory");
        return NULL;
    }

    json_t *root = NULL;
    for (int attempt = 0; attempt < 4; attempt++) {
        ad_http_resp r;
        if (ad_http_get(url, AD_HTTP_MUSICBRAINZ, &r) < 0) {
            snprintf(err, err_len, "could not reach MusicBrainz: %s", r.error);
            ad_http_resp_free(&r);
            break;
        }
        *status = r.status;
        if (r.status == 503 || r.status == 429) {
            ad_http_resp_free(&r);
            continue;
        }
        if (r.status == 404) {
            snprintf(err, err_len, "not found on MusicBrainz");
            ad_http_resp_free(&r);
            break;
        }
        if (r.status >= 400) {
            snprintf(err, err_len, "MusicBrainz answered with status %ld", r.status);
            ad_http_resp_free(&r);
            break;
        }
        json_error_t jerr;
        root = json_loadb((const char *)r.data, r.size, 0, &jerr);
        if (!root)
            snprintf(err, err_len, "MusicBrainz' answer does not parse: %s", jerr.text);
        ad_http_resp_free(&r);
        break;
    }
    if (!root && !err[0])
        snprintf(err, err_len, "MusicBrainz is busy, try again later");

    av_free(url);
    return root;
}

int ad_release_lookup(const char *mbid, ad_release **out, char *err, size_t err_len)
{
    err[0] = '\0';
    if (!ad_is_mbid(mbid)) {
        snprintf(err, err_len, "\"%s\" is not a MusicBrainz ID", mbid);
        return AVERROR(EINVAL);
    }

    char path[128];
    snprintf(path, sizeof(path), "release/%s?inc=" INC, mbid);
    long status = 0;
    json_t *root = mb_get(path, err, err_len, &status);
    if (!root)
        return status == 404 ? AVERROR(ENOENT) : AVERROR_EXTERNAL;

    int ret = ad_release_from_json(root, out);
    json_decref(root);
    if (ret < 0)
        snprintf(err, err_len, "MusicBrainz' answer is not a release");
    return ret;
}

int ad_releases_by_discid(const char *discid, ad_release ***out, int *nb,
                          char *err, size_t err_len)
{
    *out = NULL;
    *nb = 0;
    err[0] = '\0';

    char path[192];
    snprintf(path, sizeof(path), "discid/%s?cdstubs=no&inc=" INC_DISCID, discid);
    long status = 0;
    json_t *root = mb_get(path, err, err_len, &status);
    if (!root) {
        if (status == 404) {
            err[0] = '\0';
            return 0;
        }
        return AVERROR_EXTERNAL;
    }

    json_t *releases = json_object_get(root, "releases");
    int n = json_is_array(releases) ? json_array_size(releases) : 0;
    if (n) {
        *out = av_calloc(n, sizeof(**out));
        if (!*out) {
            json_decref(root);
            return AVERROR(ENOMEM);
        }
    }
    size_t i;
    json_t *rj;
    json_array_foreach(releases, i, rj) {
        if (ad_release_from_json(rj, &(*out)[*nb]) >= 0)
            (*nb)++;
    }
    json_decref(root);
    return 0;
}

int ad_release_fit_medium(const ad_release *r, int medium, const char *discid,
                          const int *disc_ms, int nb_disc_tracks, ad_fit *f)
{
    const ad_medium *m = NULL;
    for (int i = 0; i < r->nb_media; i++)
        if (r->media[i].position == medium)
            m = &r->media[i];
    if (!m)
        return -1;

    memset(f, 0, sizeof(*f));
    f->medium = m->position;
    f->nb_disc_tracks = nb_disc_tracks;
    f->nb_release_tracks = m->nb_tracks;
    f->count_matches = m->nb_tracks == nb_disc_tracks;

    for (int i = 0; discid && discid[0] && i < m->nb_discids; i++)
        if (!strcmp(m->discids[i], discid))
            f->discid_match = 1;

    f->nb_tracks = FFMIN(nb_disc_tracks, m->nb_tracks);
    f->tracks = av_calloc(FFMAX(f->nb_tracks, 1), sizeof(*f->tracks));
    if (!f->tracks)
        return AVERROR(ENOMEM);

    int within = 1;
    for (int i = 0; i < f->nb_tracks; i++) {
        ad_fit_track *ft = &f->tracks[i];
        ft->disc_ms = disc_ms[i];
        ft->release_ms = m->tracks[i].length_ms;
        if (ft->release_ms) {
            f->lengths_known++;
            ft->delta_ms = ft->release_ms - ft->disc_ms;
            int a = abs(ft->delta_ms);
            f->max_delta_ms = FFMAX(f->max_delta_ms, a);
            f->total_delta_ms += a;
            if (a > AD_FIT_TOLERANCE_MS)
                within = 0;
        } else {
            f->lengths_missing++;
        }
    }

    if (f->discid_match) {
        f->fits = 1;
        snprintf(f->note, sizeof(f->note), "holds the disc's disc ID");
    } else if (!f->count_matches) {
        f->fits = 0;
        snprintf(f->note, sizeof(f->note),
                 "does not fit: %i tracks, the disc has %i",
                 m->nb_tracks, nb_disc_tracks);
    } else if (!within) {
        f->fits = 0;
        snprintf(f->note, sizeof(f->note),
                 "does not fit: a track is %.1f s off, more than %i s",
                 f->max_delta_ms / 1000.0, AD_FIT_TOLERANCE_MS / 1000);
    } else if (!f->lengths_known) {
        f->fits = 1;
        snprintf(f->note, sizeof(f->note),
                 "fits on track count alone: the release gives no track lengths");
    } else if (f->lengths_missing) {
        f->fits = 1;
        snprintf(f->note, sizeof(f->note),
                 "fits: %i tracks within %i s, %i without a length to compare",
                 f->lengths_known, AD_FIT_TOLERANCE_MS / 1000, f->lengths_missing);
    } else {
        f->fits = 1;
        snprintf(f->note, sizeof(f->note),
                 "fits: every track within %.1f s", f->max_delta_ms / 1000.0);
    }

    return 0;
}

static int fit_rank(const ad_fit *f)
{
    if (f->discid_match)
        return 0;
    if (f->fits && f->lengths_known)
        return 1;
    if (f->fits)
        return 2;
    if (f->count_matches)
        return 3;
    return 4;
}

static int cmp_fit(const void *a, const void *b)
{
    const ad_fit *fa = a, *fb = b;
    int ra = fit_rank(fa), rb = fit_rank(fb);
    if (ra != rb)
        return ra - rb;
    if (ra == 4) {
        int da = abs(fa->nb_release_tracks - fa->nb_disc_tracks);
        int db = abs(fb->nb_release_tracks - fb->nb_disc_tracks);
        if (da != db)
            return da - db;
    }
    if (fa->total_delta_ms != fb->total_delta_ms)
        return fa->total_delta_ms < fb->total_delta_ms ? -1 : 1;
    return fa->medium - fb->medium;
}

int ad_release_fit(const ad_release *r, const char *discid,
                   const int *disc_ms, int nb_disc_tracks,
                   ad_fit **fits, int *nb_fits)
{
    *nb_fits = 0;
    *fits = av_calloc(FFMAX(r->nb_media, 1), sizeof(**fits));
    if (!*fits)
        return AVERROR(ENOMEM);

    for (int i = 0; i < r->nb_media; i++) {
        int ret = ad_release_fit_medium(r, r->media[i].position, discid,
                                        disc_ms, nb_disc_tracks, &(*fits)[*nb_fits]);
        if (ret == AVERROR(ENOMEM)) {
            ad_fits_free(fits, nb_fits);
            return ret;
        }
        if (ret >= 0)
            (*nb_fits)++;
    }

    qsort(*fits, *nb_fits, sizeof(**fits), cmp_fit);
    return 0;
}

void ad_fits_free(ad_fit **fits, int *nb_fits)
{
    for (int i = 0; *fits && i < *nb_fits; i++)
        av_freep(&(*fits)[i].tracks);
    av_freep(fits);
    *nb_fits = 0;
}

int ad_ctx_audio_lengths(ad_ctx *ctx, int *lengths_ms, int max)
{
    int n = 0, last_audio = -1;
    for (int i = 0; i < ctx->nb_cd_tracks; i++)
        if (!ctx->tracks[i].track_is_data)
            last_audio = i;

    for (int i = 0; i <= last_audio && n < max; i++) {
        if (ctx->tracks[i].track_is_data)
            continue;
        lsn_t end = (i == last_audio) ? ctx->id_leadout_lsn : ctx->tracks[i + 1].start_lsn;
        lengths_ms[n++] = (int)((int64_t)(end - ctx->tracks[i].start_lsn) * 1000 / 75);
    }
    return n;
}

static void set_meta(AVDictionary **d, const char *key, const char *val)
{
    if (val && val[0])
        av_dict_set(d, key, val, 0);
}

int ad_release_apply(ad_ctx *ctx, const ad_release *r, int medium)
{
    int lengths[AD_MAX_TRACKS];
    int nb = ad_ctx_audio_lengths(ctx, lengths, AD_MAX_TRACKS);
    const char *discid = dict_get(ctx->meta, "musicbrainz_discid");

    /* The medium that is the disc, unless one was chosen */
    if (!medium) {
        ad_fit *fits = NULL;
        int nb_fits = 0;
        if (ad_release_fit(r, discid, lengths, nb, &fits, &nb_fits) < 0)
            return AVERROR(ENOMEM);
        if (!nb_fits) {
            ad_error(ctx, "The release %s lists no media to take the tracks from!\n", r->id);
            return AVERROR(EINVAL);
        }
        if (nb_fits > 1 && fits[0].fits && fits[1].fits &&
            fit_rank(&fits[0]) == fit_rank(&fits[1]) && !fits[0].discid_match &&
            fits[0].total_delta_ms == fits[1].total_delta_ms) {
            ad_error(ctx, "Several of the release's media could be this disc, pick one!\n");
            ad_fits_free(&fits, &nb_fits);
            return AVERROR(EINVAL);
        }
        medium = fits[0].medium;
        ad_fits_free(&fits, &nb_fits);
    }

    const ad_medium *m = NULL;
    for (int i = 0; i < r->nb_media; i++)
        if (r->media[i].position == medium)
            m = &r->media[i];
    if (!m) {
        ad_error(ctx, "The release %s has no medium %i!\n", r->id, medium);
        return AVERROR(EINVAL);
    }

    ad_fit fit;
    if (ad_release_fit_medium(r, medium, discid, lengths, nb, &fit) < 0)
        return AVERROR(ENOMEM);
    snprintf(ctx->fit_note, sizeof(ctx->fit_note), "medium %i of %i%s%s%s %s",
             medium, r->nb_media, m->format ? " (" : "", m->format ? m->format : "",
             m->format ? ")" : "", fit.note);
    ad_log_term(ctx, "Release: %s - %s, %s\n", r->artist ? r->artist : "?",
                r->title ? r->title : "?", ctx->fit_note);
    if (!fit.fits)
        ad_log_term(ctx, "WARNING: tagging with a medium that does not fit the disc, as asked\n");
    av_freep(&fit.tracks);
    ctx->medium = medium;

    /* The album, under cyanrip's keys */
    ctx->placeholder_album = 0;
    set_meta(&ctx->meta, "musicbrainz_albumid", r->id);
    set_meta(&ctx->meta, "releasecomment", r->disambiguation);
    set_meta(&ctx->meta, "date", r->date);
    set_meta(&ctx->meta, "album", r->title);
    set_meta(&ctx->meta, "barcode", r->barcode);
    set_meta(&ctx->meta, "packaging", r->packaging);
    set_meta(&ctx->meta, "country", r->country);
    set_meta(&ctx->meta, "releasestatus", r->status);
    set_meta(&ctx->meta, "catalognumber", r->catalognumber);
    set_meta(&ctx->meta, "label", r->label);
    set_meta(&ctx->meta, "album_artist", r->artist);
    set_meta(&ctx->meta, "originaldate", r->original_date);
    set_meta(&ctx->meta, "releasetype", r->type);
    set_meta(&ctx->meta, "musicbrainz_releasegroupid", r->rg_id);
    set_meta(&ctx->meta, "discname", m->title);
    set_meta(&ctx->meta, "format", m->format);
    av_dict_set_int(&ctx->meta, "disc", medium, 0);
    av_dict_set_int(&ctx->meta, "totaldiscs", r->nb_media, 0);
    for (int i = 0; i < r->nb_artist_ids; i++)
        ad_strv_add(&ctx->album_artist_ids, &ctx->nb_album_artist_ids, r->artist_ids[i]);

    /* Its tracks onto the disc's audio tracks, in order */
    int j = 0;
    for (int i = 0; i < ctx->nb_cd_tracks && j < m->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->track_is_data)
            continue;
        const ad_release_track *rt = &m->tracks[j++];
        set_meta(&t->meta, "title", rt->title);
        set_meta(&t->meta, "artist", rt->artist);
        set_meta(&t->meta, "musicbrainz_recordingid", rt->recording_id);
        set_meta(&t->meta, "musicbrainz_releasetrackid", rt->track_id);
        av_dict_set_int(&t->meta, "track", rt->position, 0);
        av_dict_set_int(&t->meta, "tracktotal", m->nb_tracks, 0);
        for (int a = 0; a < rt->nb_artist_ids; a++)
            ad_strv_add(&t->artist_ids, &t->nb_artist_ids, rt->artist_ids[a]);
        for (int a = 0; a < rt->nb_isrcs; a++)
            ad_strv_add(&t->isrcs, &t->nb_isrcs, rt->isrcs[a]);
    }

    return 0;
}
