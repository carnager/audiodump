/*
 * This file is part of audiodump.
 */

#include "jsonout.h"

json_t *ad_json_str(const char *s)
{
    return s ? json_string(s) : json_null();
}

static json_t *lsn_or_null(int32_t lsn)
{
    return lsn < 0 ? json_null() : json_integer(lsn);
}

json_t *ad_json_disc(const ad_disc_info *info)
{
    json_t *tracks = json_array();
    for (int i = 0; i < info->nb_tracks; i++) {
        const ad_disc_track *t = &info->tracks[i];
        int32_t end = t->end_lsn;
        json_t *jt = json_pack("{s:i, s:s, s:o, s:i, s:i, s:i, s:b}",
                               "number", t->number,
                               "type", t->is_data ? "data" : "audio",
                               "pregap_lsn", lsn_or_null(t->pregap_lsn),
                               "start_lsn", t->start_lsn,
                               "end_lsn", end,
                               "frames", end - t->start_lsn + 1,
                               "preemphasis", t->preemphasis);
        if (t->is_data)
            json_object_set_new(jt, "mode", json_integer(t->data_mode));
        if (t->title || t->performer)
            json_object_set_new(jt, "cdtext", json_pack("{s:o, s:o}",
                                "title", ad_json_str(t->title),
                                "performer", ad_json_str(t->performer)));
        json_array_append_new(tracks, jt);
    }

    char arid[32];
    snprintf(arid, sizeof(arid), "%08x-%08x-%08x", info->ar_id1, info->ar_id2, info->ar_cddb);

    json_t *j = json_pack("{s:i, s:i, s:i, s:i, s:o, s:o, s:o, s:o, s:o, s:o, s:o}",
                          "first_track", info->first_track,
                          "track_count", info->nb_tracks,
                          "leadout_lsn", info->leadout_lsn,
                          "duration_frames", info->leadout_lsn,
                          "mcn", ad_json_str(info->mcn[0] ? info->mcn : NULL),
                          "discid", ad_json_str(info->discid[0] ? info->discid : NULL),
                          "cddb", ad_json_str(info->cddb[0] ? info->cddb : NULL),
                          "toc", ad_json_str(info->toc[0] ? info->toc : NULL),
                          "musicbrainz_url", ad_json_str(info->toc_url),
                          "accuraterip", info->audio_tracks ?
                              json_pack("{s:s, s:i}", "id", arid,
                                        "audio_tracks", info->audio_tracks) : json_null(),
                          "tracks", tracks);
    if (info->title || info->performer)
        json_object_set_new(j, "cdtext", json_pack("{s:o, s:o}",
                            "title", ad_json_str(info->title),
                            "performer", ad_json_str(info->performer)));
    else
        json_object_set_new(j, "cdtext", json_null());
    return j;
}

json_t *ad_json_release(const ad_release *r)
{
    json_t *media = json_array();
    for (int i = 0; i < r->nb_media; i++) {
        const ad_medium *m = &r->media[i];
        json_t *tracks = json_array();
        for (int k = 0; k < m->nb_tracks; k++) {
            const ad_release_track *t = &m->tracks[k];
            json_array_append_new(tracks, json_pack("{s:i, s:o, s:o, s:o, s:o}",
                                  "position", t->position,
                                  "title", ad_json_str(t->title),
                                  "artist", ad_json_str(t->artist),
                                  "length_ms", t->length_ms ? json_integer(t->length_ms) : json_null(),
                                  "recording", ad_json_str(t->recording_id)));
        }
        json_array_append_new(media, json_pack("{s:i, s:o, s:o, s:i, s:o}",
                              "position", m->position,
                              "format", ad_json_str(m->format),
                              "title", ad_json_str(m->title),
                              "track_count", m->nb_tracks,
                              "tracks", tracks));
    }

    return json_pack("{s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o, s:o}",
                     "id", ad_json_str(r->id),
                     "title", ad_json_str(r->title),
                     "artist", ad_json_str(r->artist),
                     "date", ad_json_str(r->date),
                     "country", ad_json_str(r->country),
                     "status", ad_json_str(r->status),
                     "type", ad_json_str(r->type),
                     "barcode", ad_json_str(r->barcode),
                     "label", ad_json_str(r->label),
                     "catalog_number", ad_json_str(r->catalognumber),
                     "disambiguation", ad_json_str(r->disambiguation),
                     "media", media);
}

json_t *ad_json_fit_one(const ad_fit *f)
{
    json_t *tracks = json_array();
    for (int i = 0; i < f->nb_tracks; i++) {
        const ad_fit_track *t = &f->tracks[i];
        json_array_append_new(tracks, json_pack("{s:i, s:i, s:o, s:o}",
                              "position", i + 1,
                              "disc_ms", t->disc_ms,
                              "release_ms", t->release_ms ? json_integer(t->release_ms) : json_null(),
                              "off_ms", t->release_ms ? json_integer(t->delta_ms) : json_null()));
    }
    return json_pack("{s:i, s:b, s:b, s:s, s:b, s:i, s:i, s:i, s:i, s:i, s:o}",
                     "medium", f->medium,
                     "fits", f->fits,
                     "discid_match", f->discid_match,
                     "note", f->note,
                     "track_count_matches", f->count_matches,
                     "disc_tracks", f->nb_disc_tracks,
                     "release_tracks", f->nb_release_tracks,
                     "lengths_known", f->lengths_known,
                     "lengths_missing", f->lengths_missing,
                     "max_off_ms", f->max_delta_ms,
                     "tracks", tracks);
}

json_t *ad_json_fit(const ad_release *r, const ad_disc_info *info)
{
    int lengths[100];
    int n = ad_disc_audio_lengths(info, lengths, 100);
    ad_fit *fits = NULL;
    int nb = 0;
    json_t *media = json_array();
    if (ad_release_fit(r, info->discid, lengths, n, &fits, &nb) >= 0) {
        for (int i = 0; i < nb; i++)
            json_array_append_new(media, ad_json_fit_one(&fits[i]));
        ad_fits_free(&fits, &nb);
    }
    return json_pack("{s:o, s:o}", "release", ad_json_release(r), "media", media);
}

json_t *ad_json_releases_for_disc(const ad_disc_info *info, char *err, size_t err_len)
{
    if (!info->discid[0]) {
        snprintf(err, err_len, "the disc has no disc ID");
        return NULL;
    }

    ad_release **rs = NULL;
    int nb = 0;
    if (ad_releases_by_discid(info->discid, &rs, &nb, err, err_len) < 0)
        return NULL;

    int lengths[100];
    int n = ad_disc_audio_lengths(info, lengths, 100);

    json_t *arr = json_array();
    for (int i = 0; i < nb; i++) {
        ad_fit *fits = NULL;
        int nf = 0;
        json_t *medium = json_null();
        if (ad_release_fit(rs[i], info->discid, lengths, n, &fits, &nf) >= 0 && nf)
            medium = ad_json_fit_one(&fits[0]);
        ad_fits_free(&fits, &nf);
        json_array_append_new(arr, json_pack("{s:o, s:o}",
                              "release", ad_json_release(rs[i]),
                              "medium", medium));
    }
    ad_releases_free(&rs, &nb);
    return json_pack("{s:s, s:o}", "discid", info->discid, "releases", arr);
}
