/*
 * This file is part of audiodump.
 *
 * Reduced from cyanrip's naming.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later: the sanitizer, the
 * track number padding and the trimming of path components are cyanrip's.
 */

#include <libavutil/avstring.h>
#include <libavutil/bprint.h>

#include "naming.h"

struct CRIPCharReplacement {
    const char from;
    const char to_u[5];
} crip_char_replacement[] = {
    { '<', "‹" },
    { '>', "›" },
    { ':', "∶" },
    { '|', "│" },
    { '?', "？" },
    { '*', "∗" },
    { '/', "∕" },
    { '\\', "⧹" },
    { '"', "“" },
    { '"', "”" },
    { 0 },
};

/* cyanrip's crip_bprint_sanitize() with its default, CRIP_SANITIZE_UNICODE */
static void bprint_sanitize(AVBPrint *buf, const char *str, int sanitize_fwdslash)
{
    int quote_match = 0;

    for (const char *s = str; *s; s++) {
        struct CRIPCharReplacement *rep = NULL;
        for (int i = 0; crip_char_replacement[i].from; i++) {
            if (*s == crip_char_replacement[i].from) {
                int is_quote = crip_char_replacement[i].from == '"';
                rep = &crip_char_replacement[i + (is_quote && quote_match)];
                quote_match = (quote_match + 1) & 1;
                break;
            }
        }

        if (!rep || (rep->from == '/' && !sanitize_fwdslash))
            av_bprint_chars(buf, *s, 1);
        else
            av_bprintf(buf, "%s", rep->to_u);
    }
}

char *ad_sanitize(const char *str, int keep_slash)
{
    AVBPrint buf;
    char *ret = NULL;
    av_bprint_init(&buf, 0, AV_BPRINT_SIZE_UNLIMITED);
    bprint_sanitize(&buf, str, !keep_slash);
    av_bprint_finalize(&buf, &ret);
    return ret;
}

static const char *keys[] = {
    "albumartist", "artist", "album", "title", "track", "tracktotal", "disc",
    "totaldiscs", "year", "date", "label", "catalognumber", "discid", NULL,
};

/* Finds the key in a {} group: the first run of [a-z_] that is one */
static const char *find_key(const char *s, size_t len, size_t *kstart, size_t *klen)
{
    for (size_t i = 0; i < len;) {
        if (!((s[i] >= 'a' && s[i] <= 'z') || s[i] == '_')) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < len && ((s[j] >= 'a' && s[j] <= 'z') || s[j] == '_'))
            j++;
        for (int k = 0; keys[k]; k++) {
            if (strlen(keys[k]) == j - i && !strncmp(keys[k], s + i, j - i)) {
                *kstart = i;
                *klen = j - i;
                return keys[k];
            }
        }
        i = j;
    }
    return NULL;
}

int ad_pattern_check(const char *pattern, char *err, size_t err_len)
{
    if (!pattern || !pattern[0]) {
        snprintf(err, err_len, "the naming pattern is empty");
        return AVERROR(EINVAL);
    }
    if (pattern[0] == '/') {
        snprintf(err, err_len, "the naming pattern must be relative to the output folder");
        return AVERROR(EINVAL);
    }

    for (const char *p = pattern; *p; p++) {
        if (*p == '}') {
            snprintf(err, err_len, "unmatched \"}\" in the naming pattern");
            return AVERROR(EINVAL);
        }
        if (*p != '{')
            continue;
        const char *end = strchr(p + 1, '}');
        if (!end) {
            snprintf(err, err_len, "unterminated \"{\" in the naming pattern");
            return AVERROR(EINVAL);
        }
        if (memchr(p + 1, '{', end - p - 1)) {
            snprintf(err, err_len, "\"{\" inside \"{\" in the naming pattern");
            return AVERROR(EINVAL);
        }
        size_t ks, kl;
        if (!find_key(p + 1, end - p - 1, &ks, &kl)) {
            snprintf(err, err_len, "no known tag in \"%.*s\" in the naming pattern",
                     (int)(end - p + 1), p);
            return AVERROR(EINVAL);
        }
        p = end;
    }

    const char *last = strrchr(pattern, '/');
    if (last && !last[1]) {
        snprintf(err, err_len, "the naming pattern ends in a folder, not a file");
        return AVERROR(EINVAL);
    }

    return 0;
}

/* A tag's value for the pattern, NULL if it has none */
static char *key_value(ad_ctx *ctx, AVDictionary *meta, const char *key)
{
    const char *v = NULL;

    if (!strcmp(key, "albumartist")) {
        v = dict_get(meta, "album_artist");
        if (!v)
            v = dict_get(meta, "artist");
        if (!v)
            v = "Unknown artist";
    } else if (!strcmp(key, "artist")) {
        v = dict_get(meta, "artist");
        if (!v)
            v = dict_get(meta, "album_artist");
        if (!v)
            v = "Unknown artist";
    } else if (!strcmp(key, "title")) {
        v = dict_get(meta, "title");
        if (!v)
            v = "Unknown track";
    } else if (!strcmp(key, "year")) {
        const char *date = dict_get(meta, "date");
        if (date && strlen(date) >= 4)
            return av_strndup(date, 4);
        return NULL;
    } else if (!strcmp(key, "disc")) {
        const char *total = dict_get(meta, "totaldiscs");
        if (!total || atoi(total) < 2)
            return NULL;
        v = dict_get(meta, "disc");
    } else if (!strcmp(key, "discid")) {
        v = dict_get(meta, "musicbrainz_discid");
    } else if (!strcmp(key, "track")) {
        /* cyanrip's padding: as wide as the largest track number needs */
        const char *track = dict_get(meta, "track");
        if (!track)
            return NULL;
        int pad = 0, digits = strlen(track);
        if (((digits + pad) < 2) && ctx->nb_tracks >  9) pad++;
        if (((digits + pad) < 3) && ctx->nb_tracks > 99) pad++;
        char *val = av_mallocz(pad + digits + 1);
        if (!val)
            return NULL;
        for (int i = 0; i < pad; i++)
            val[i] = '0';
        memcpy(&val[pad], track, digits);
        return val;
    } else {
        v = dict_get(meta, key);
    }

    return v && v[0] ? av_strdup(v) : NULL;
}

static int render(ad_ctx *ctx, AVBPrint *buf, AVDictionary *meta,
                  const char *pattern, size_t len)
{
    const char *p = pattern, *end = pattern + len;
    while (p < end) {
        if (*p != '{') {
            av_bprint_chars(buf, *p++, 1);
            continue;
        }
        const char *close = memchr(p, '}', end - p);
        if (!close)
            return AVERROR(EINVAL);

        size_t ks, kl;
        const char *key = find_key(p + 1, close - p - 1, &ks, &kl);
        if (!key)
            return AVERROR(EINVAL);

        char *val = key_value(ctx, meta, key);
        if (val) {
            av_bprint_append_data(buf, p + 1, ks);
            bprint_sanitize(buf, val, 1);
            av_bprintf(buf, "%.*s", (int)(close - p - 1 - ks - kl), p + 1 + ks + kl);
            av_free(val);
        }
        p = close + 1;
    }
    return 0;
}

/* Schemes with conditionals easily produce spaces at the edges of path
 * components or before the extension, which no one ever wants */
static void crip_trim_path_components(char *path)
{
    char *dst = path, *src = path;

    while (*src) {
        /* Leading whitespace */
        while (*src == ' ' || *src == '\t')
            src++;

        /* Copy the component, tracking the end of its last non-space run */
        char *end = dst;
        while (*src && *src != '/') {
            *dst++ = *src++;
            if (dst[-1] != ' ' && dst[-1] != '\t')
                end = dst;
        }
        dst = end;

        if (*src == '/') {
            *dst++ = '/';
            src++;
        }
    }
    *dst = '\0';
}

static char *join(const char *a, const char *b, const char *ext)
{
    return av_asprintf("%s%s%s%s%s", a, a[0] && a[strlen(a) - 1] != '/' ? "/" : "",
                       b, ext ? "." : "", ext ? ext : "");
}

int ad_build_paths(ad_ctx *ctx)
{
    const char *pattern = ctx->settings.pattern ? ctx->settings.pattern : AD_DEFAULT_PATTERN;
    const char *base = ctx->settings.folder ? ctx->settings.folder : ".";
    const char *slash = strrchr(pattern, '/');
    size_t folder_len = slash ? (size_t)(slash - pattern) : 0;
    const char *file_pat = slash ? slash + 1 : pattern;
    int ret;

    char err[256];
    if ((ret = ad_pattern_check(pattern, err, sizeof(err))) < 0)
        return ret;

    /* The folder, from the album's tags */
    AVBPrint buf;
    av_bprint_init(&buf, 0, AV_BPRINT_SIZE_UNLIMITED);
    ret = render(ctx, &buf, ctx->meta, pattern, folder_len);
    char *folder_rel = NULL;
    av_bprint_finalize(&buf, &folder_rel);
    if (ret < 0 || !folder_rel) {
        av_free(folder_rel);
        return ret < 0 ? ret : AVERROR(ENOMEM);
    }
    crip_trim_path_components(folder_rel);

    av_freep(&ctx->folder_path);
    ctx->folder_path = join(base, folder_rel, NULL);

    /* The .cue and .log are named after the folder they are in */
    const char *name = strrchr(folder_rel, '/');
    name = name ? name + 1 : folder_rel;
    if (!name[0])
        name = "rip";

    av_freep(&ctx->log_path);
    av_freep(&ctx->cue_path);
    av_freep(&ctx->cover_path);
    ctx->log_path = join(ctx->folder_path, name, "log");
    ctx->cue_path = join(ctx->folder_path, name, "cue");
    ctx->cover_path = join(ctx->folder_path, "cover",
                           ctx->cover.extension ? ctx->cover.extension : "jpg");
    av_free(folder_rel);

    for (int i = 0; i < ctx->nb_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        av_bprint_init(&buf, 0, AV_BPRINT_SIZE_UNLIMITED);
        ret = render(ctx, &buf, t->meta, file_pat, strlen(file_pat));
        char *file = NULL;
        av_bprint_finalize(&buf, &file);
        if (ret < 0 || !file) {
            av_free(file);
            return ret < 0 ? ret : AVERROR(ENOMEM);
        }
        /* A file name can't hold a slash */
        for (char *c = file; *c; c++)
            if (*c == '/')
                *c = '_';
        crip_trim_path_components(file);
        av_freep(&t->path);
        t->path = join(ctx->folder_path, file, t->track_is_data ? "bin" : "flac");
        av_free(file);
    }

    if (!ctx->log_path || !ctx->cue_path || !ctx->cover_path || !ctx->folder_path)
        return AVERROR(ENOMEM);

    return 0;
}
