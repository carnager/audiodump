/*
 * This file is part of audiodump.
 *
 * In place of cyanrip's musicbrainz.c: MusicBrainz' JSON web service, for a
 * release by its MBID (any release, a digital one too), and the releases
 * that hold a disc ID. And how well a release's media fit the disc.
 */

#pragma once

#include <jansson.h>

#include "audiodump.h"

typedef struct ad_release_track {
    int position;
    char *number;
    char *title;
    char *artist;            /* The credit as written */
    char **artist_ids;
    int nb_artist_ids;
    char *recording_id;
    char *track_id;
    char **isrcs;
    int nb_isrcs;
    int length_ms;           /* 0: unknown */
} ad_release_track;

typedef struct ad_medium {
    int position;
    char *format;
    char *title;
    ad_release_track *tracks;
    int nb_tracks;
    char **discids;
    int nb_discids;
} ad_medium;

struct ad_release {
    char *id;
    char *title;
    char *artist;
    char **artist_ids;
    int nb_artist_ids;
    char *date;
    char *country;
    char *status;
    char *barcode;
    char *packaging;
    char *disambiguation;
    char *label;
    char *catalognumber;
    char *rg_id;
    char *type;              /* Primary and secondary types, "; " between */
    char *original_date;
    ad_medium *media;
    int nb_media;
};

/* A release by its MBID */
int ad_release_lookup(const char *mbid, ad_release **out, char *err, size_t err_len);

/* The releases holding a disc ID; none found is not an error */
int ad_releases_by_discid(const char *discid, ad_release ***out, int *nb,
                          char *err, size_t err_len);

/* From MusicBrainz' JSON for one release */
int ad_release_from_json(json_t *j, ad_release **out);

void ad_release_free(ad_release **r);
void ad_releases_free(ad_release ***r, int *nb);

/* How a release's medium fits the disc */
#define AD_FIT_TOLERANCE_MS 2000

typedef struct ad_fit_track {
    int disc_ms;
    int release_ms;          /* 0: the release gives none */
    int delta_ms;            /* release - disc, 0 when unknown */
} ad_fit_track;

typedef struct ad_fit {
    int medium;              /* Its position */
    int discid_match;        /* The medium holds the disc's disc ID: no fitting needed */
    int fits;                /* Same track count, every known length within the tolerance */
    int count_matches;
    int nb_disc_tracks;
    int nb_release_tracks;
    int lengths_known;       /* How many of the release's tracks have a length */
    int lengths_missing;     /* Matched on track count alone, for these */
    int max_delta_ms;
    int64_t total_delta_ms;
    ad_fit_track *tracks;    /* min(nb_disc_tracks, nb_release_tracks) of them */
    int nb_tracks;
    char note[256];          /* What to tell the person, plainly */
} ad_fit;

/* Every medium of the release set against the disc, best first */
int ad_release_fit(const ad_release *r, const char *discid,
                   const int *disc_ms, int nb_disc_tracks,
                   ad_fit **fits, int *nb_fits);
void ad_fits_free(ad_fit **fits, int *nb_fits);

/* The fit of one medium, -1 if there is none at that position */
int ad_release_fit_medium(const ad_release *r, int medium, const char *discid,
                          const int *disc_ms, int nb_disc_tracks, ad_fit *fit);

/* Tags the rip with the release's medium: fills ctx->meta and the tracks */
int ad_release_apply(ad_ctx *ctx, const ad_release *r, int medium);

/* The disc's audio track lengths as MusicBrainz counts them, in ms */
int ad_ctx_audio_lengths(ad_ctx *ctx, int *lengths_ms, int max);

/* Whether a string looks like an MBID */
int ad_is_mbid(const char *s);
