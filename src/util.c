/*
 * This file is part of audiodump. Ported in part from cyanrip's utils.c,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#include <errno.h>
#include <time.h>
#include <sys/stat.h>

#include <libavutil/avstring.h>
#include <libavutil/mem.h>

#include "audiodump.h"

char *cr_ffmpeg_file_path(const char *path)
{
    const char *file_proto = "file:";
    const int len = strlen(path) + strlen(file_proto) + 1;
    char *rep_str = av_mallocz(len);
    if (!rep_str)
        return NULL;

    av_strlcpy(rep_str, file_proto, len);
    av_strlcat(rep_str, path, len);
    return rep_str;
}

int64_t ad_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int ad_strv_add(char ***v, int *n, const char *s)
{
    char **nv = av_realloc_array(*v, *n + 2, sizeof(*nv));
    if (!nv)
        return AVERROR(ENOMEM);
    *v = nv;
    nv[*n] = av_strdup(s);
    if (!nv[*n])
        return AVERROR(ENOMEM);
    nv[++(*n)] = NULL;
    return 0;
}

void ad_strv_free(char ***v, int *n)
{
    for (int i = 0; *v && i < *n; i++)
        av_free((*v)[i]);
    av_freep(v);
    *n = 0;
}

int ad_path_exists(const char *path)
{
    struct stat st;
    return !stat(path, &st);
}

int ad_mkdirs_for(const char *path)
{
    char *p = av_strdup(path);
    if (!p)
        return AVERROR(ENOMEM);
    for (char *s = strchr(p + 1, '/'); s; s = strchr(s + 1, '/')) {
        *s = '\0';
        if (mkdir(p, 0755) && errno != EEXIST) {
            int err = AVERROR(errno);
            av_free(p);
            return err;
        }
        *s = '/';
    }
    av_free(p);
    return 0;
}

char *ad_read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *buf = NULL;
    size_t len = 0, alloc = 0;
    for (;;) {
        if (alloc - len < 4096) {
            alloc = alloc ? alloc * 2 : 8192;
            char *nb = av_realloc(buf, alloc);
            if (!nb) {
                av_free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
        }
        size_t r = fread(buf + len, 1, alloc - len - 1, f);
        len += r;
        if (!r)
            break;
    }
    fclose(f);
    buf[len] = '\0';
    if (size)
        *size = len;
    return buf;
}

static const char *pregap_names[] = {
    [AD_PREGAP_DEFAULT] = "default",
    [AD_PREGAP_DROP]    = "drop",
    [AD_PREGAP_MERGE]   = "merge",
    [AD_PREGAP_TRACK]   = "track",
};

const char *ad_pregap_action_name(enum ad_pregap_action a)
{
    return a <= AD_PREGAP_TRACK ? pregap_names[a] : "default";
}

int ad_pregap_action_parse(const char *s)
{
    for (int i = 0; i <= AD_PREGAP_TRACK; i++)
        if (!strcmp(s, pregap_names[i]))
            return i;
    return -1;
}
