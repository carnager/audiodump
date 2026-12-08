/*
 * This file is part of audiodump.
 */

#include "tags.h"

/* Internal (cyanrip's) key, the Vorbis comment it goes in */
static const struct { const char *key, *tag; } album_map[] = {
    { "album",                      "ALBUM"                      },
    { "album_artist",               "ALBUMARTIST"                },
    { "date",                       "DATE"                       },
    { "originaldate",               "ORIGINALDATE"               },
    { "label",                      "LABEL"                      },
    { "catalognumber",              "CATALOGNUMBER"              },
    { "barcode",                    "BARCODE"                    },
    { "format",                     "MEDIA"                      },
    { "releasetype",                "RELEASETYPE"                },
    { "releasestatus",              "RELEASESTATUS"              },
    { "country",                    "RELEASECOUNTRY"             },
    { "musicbrainz_albumid",        "MUSICBRAINZ_ALBUMID"        },
    { "musicbrainz_releasegroupid", "MUSICBRAINZ_RELEASEGROUPID" },
};

static const struct { const char *key, *tag; } track_map[] = {
    { "title",                      "TITLE"                      },
    { "artist",                     "ARTIST"                     },
    { "musicbrainz_recordingid",    "MUSICBRAINZ_TRACKID"        },
    { "musicbrainz_releasetrackid", "MUSICBRAINZ_RELEASETRACKID" },
};

static int set(AVDictionary **d, const char *tag, const char *val)
{
    if (!val || !val[0])
        return 0;
    return av_dict_set(d, tag, val, AV_DICT_MULTIKEY);
}

int ad_tags_for_track(ad_ctx *ctx, ad_track *t, AVDictionary **tags)
{
    int ret = 0;
    const int tagged = !!ctx->release;

    if (!t->placeholder_title)
        ret |= set(tags, "TITLE", dict_get(t->meta, "title"));
    for (int i = 1; i < FF_ARRAY_ELEMS(track_map); i++)
        ret |= set(tags, track_map[i].tag, dict_get(t->meta, track_map[i].key));

    if (!tagged && !dict_get(t->meta, "artist"))
        ret |= set(tags, "ARTIST", dict_get(t->meta, "album_artist"));

    for (int i = 0; i < FF_ARRAY_ELEMS(album_map); i++) {
        if (!strcmp(album_map[i].key, "album") && ctx->placeholder_album)
            continue;
        /* Picard writes the release type's parts as separate values */
        if (!strcmp(album_map[i].key, "releasetype")) {
            const char *v = dict_get(t->meta, "releasetype");
            char *copy = v ? av_strdup(v) : NULL, *save = NULL;
            for (char *p = copy ? strtok_r(copy, ";", &save) : NULL; p;
                 p = strtok_r(NULL, ";", &save))
                ret |= set(tags, "RELEASETYPE", p + strspn(p, " "));
            av_free(copy);
            continue;
        }
        ret |= set(tags, album_map[i].tag, dict_get(t->meta, album_map[i].key));
    }

    ret |= set(tags, "TRACKNUMBER", dict_get(t->meta, "track"));
    ret |= set(tags, "TRACKTOTAL", dict_get(t->meta, "tracktotal"));
    ret |= set(tags, "TOTALTRACKS", dict_get(t->meta, "tracktotal"));
    if (tagged) {
        ret |= set(tags, "DISCNUMBER", dict_get(t->meta, "disc"));
        ret |= set(tags, "DISCTOTAL", dict_get(t->meta, "totaldiscs"));
        ret |= set(tags, "TOTALDISCS", dict_get(t->meta, "totaldiscs"));
    }

    /* The ISRC read from the disc wins over the release's */
    if (t->disc_isrc) {
        ret |= set(tags, "ISRC", t->disc_isrc);
    } else {
        for (int i = 0; i < t->nb_isrcs; i++)
            ret |= set(tags, "ISRC", t->isrcs[i]);
    }

    for (int i = 0; i < t->nb_artist_ids; i++)
        ret |= set(tags, "MUSICBRAINZ_ARTISTID", t->artist_ids[i]);
    for (int i = 0; i < ctx->nb_album_artist_ids; i++)
        ret |= set(tags, "MUSICBRAINZ_ALBUMARTISTID", ctx->album_artist_ids[i]);

    /* Measured while ripping */
    const AVDictionaryEntry *e = NULL;
    while ((e = av_dict_get(t->meta, "", e, AV_DICT_IGNORE_SUFFIX)))
        if (!strncmp(e->key, "REPLAYGAIN_", 11) || !strncmp(e->key, "R128_", 5))
            ret |= set(tags, e->key, e->value);

    return ret < 0 ? ret : 0;
}
