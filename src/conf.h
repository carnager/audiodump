/*
 * This file is part of audiodump.
 *
 * ~/.config/audiodump/audiodump.conf, in the same plain "key = value" form
 * as melodyd.conf, "#" starting a comment:
 *
 *   address  = 127.0.0.1:5040      where the API listens
 *   folder   = ~/Music/Rips        where rips go
 *   pattern  = {albumartist}/{album}{ (disc)}/{disc.}{track} - {title}
 *   retries  = 10                  retries per frame
 *   device   = /dev/sr0            the drive the command line uses
 *   drives   = /dev/sr1, a.cue     drives to serve besides the ones udev finds
 *   udev     = yes                 whether to look for drives with udev
 *   contact  = you@example.org     for MusicBrainz' User-Agent, optional
 *   offset.<vendor model> = 6      a drive's offset, set by hand
 *
 * Offsets found by audiodump are kept in ~/.config/audiodump/offsets, per
 * drive model; one set here by hand wins.
 */

#pragma once

#include <stddef.h>

typedef struct ad_conf_offset {
    char *model;
    int offset;
    int by_hand;
} ad_conf_offset;

typedef struct ad_conf {
    char *dir;          /* The configuration folder */
    char *path;         /* The configuration file */
    char *host;
    int port;
    char *folder;
    char *pattern;
    int retries;
    char *device;
    char **drives;
    int nb_drives;
    int udev;
    char *contact;
    ad_conf_offset *offsets;
    int nb_offsets;
} ad_conf;

int ad_conf_load(ad_conf *conf, const char *path, char *err, size_t err_len);
void ad_conf_free(ad_conf *conf);

/* The drive's vendor and model, as kept with its offset */
int ad_drive_model(const char *dev, char *buf, size_t len);

/* The offset known for the drive in dev, 0 if one is, <0 if none */
int ad_conf_drive_offset(ad_conf *conf, const char *dev, int *offset);
int ad_conf_model_offset(ad_conf *conf, const char *model, int *offset);

/* Keeps an offset found for every drive of a model */
int ad_conf_store_offset(ad_conf *conf, const char *model, int offset);

/* The API token, made on first start */
int ad_conf_token(ad_conf *conf, char *token, size_t len, char *err, size_t err_len);
