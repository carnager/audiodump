/*
 * This file is part of audiodump. Ported from cyanrip's utils.h,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libavutil/rational.h>
#include <libavutil/mathematics.h>
#include <libavutil/dict.h>

char *cr_ffmpeg_file_path(const char *path);

static inline const char *dict_get(const AVDictionary *dict, const char *key)
{
    const AVDictionaryEntry *e = av_dict_get(dict, key, NULL, 0);
    return e ? e->value : NULL;
}

static inline void cyanrip_frames_to_cue(uint32_t frames, char *str)
{
    if (!str)
        return;
    const uint32_t min  = frames / (75 * 60);
    const uint32_t sec  = (frames - (min * 75 * 60)) / 75;
    const uint32_t left = frames - (min * 75 * 60) - (sec * 75);
    snprintf(str, 16, "%02i:%02i:%02i", min, sec, left);
}

/**
 * Writes the duration, in MSF as IEC/MMC specify the string (min:sec.ff), to
 * the char*. Min can be larger than 59. Make sure that the char* is at least 13
 * bytes long. Frames is nice to avoid any potential rounding error.
 */
static inline void cyanrip_frames_to_duration(uint32_t frames, char *str)
{
    if (!str)
        return;
    // 75 frames per second
    const uint32_t min    = frames / (75 * 60);
    const uint32_t sec    = (frames / 75) % 60;
    const uint32_t remain = frames % 75;
    snprintf(str, 13, "%02i:%02i.%02i", min, sec, remain);
}

static inline int cmp_numbers(const void *a, const void *b)
{
    return *((int *)a) > *((int *)b);
}

/* An MCN or ISRC of nothing but zeroes is none at all */
static inline int crip_code_is_set(const char *code)
{
    return code[strspn(code, "0")] != '\0';
}

/* Monotonic time in microseconds */
int64_t ad_time_us(void);

/* A NULL-terminated string list */
int ad_strv_add(char ***v, int *n, const char *s);
void ad_strv_free(char ***v, int *n);

/* Whether a path exists */
int ad_path_exists(const char *path);

/* Creates every directory leading up to the file at path */
int ad_mkdirs_for(const char *path);

/* Reads a whole file, NUL-terminated; NULL on failure */
char *ad_read_file(const char *path, size_t *size);
