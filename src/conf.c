/*
 * This file is part of audiodump.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/random.h>
#include <sys/stat.h>

#include <cdio/cdio.h>
#include <libavutil/mem.h>
#include <libavutil/avstring.h>

#include "conf.h"
#include "naming.h"
#include "disc.h"
#include "util.h"

static pthread_mutex_t offsets_lock = PTHREAD_MUTEX_INITIALIZER;

static char *expand_home(const char *s)
{
    if (s[0] == '~' && (s[1] == '/' || !s[1])) {
        const char *home = getenv("HOME");
        return av_asprintf("%s%s", home ? home : "", s + 1);
    }
    return av_strdup(s);
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    size_t l = strlen(s);
    while (l && isspace((unsigned char)s[l - 1]))
        s[--l] = '\0';
    return s;
}

static int truthy(const char *v)
{
    return !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcmp(v, "1") ||
           !strcasecmp(v, "on");
}

static void add_offset(ad_conf *conf, const char *model, int offset, int by_hand)
{
    for (int i = 0; i < conf->nb_offsets; i++) {
        if (!strcmp(conf->offsets[i].model, model)) {
            if (by_hand || !conf->offsets[i].by_hand) {
                conf->offsets[i].offset = offset;
                conf->offsets[i].by_hand = by_hand;
            }
            return;
        }
    }
    ad_conf_offset *n = av_realloc_array(conf->offsets, conf->nb_offsets + 1, sizeof(*n));
    if (!n)
        return;
    conf->offsets = n;
    n[conf->nb_offsets].model = av_strdup(model);
    n[conf->nb_offsets].offset = offset;
    n[conf->nb_offsets].by_hand = by_hand;
    conf->nb_offsets++;
}

/* Reads "key = value" lines; the callback returns <0 to fail */
static int read_kv(const char *path, int (*cb)(void *, const char *, const char *, int),
                   void *opaque, int must_exist, char *err, size_t err_len)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        if (!must_exist && errno == ENOENT)
            return 0;
        snprintf(err, err_len, "Can't read %s: %s", path, strerror(errno));
        return -1;
    }
    char line[2048];
    int lineno = 0, ret = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *s = trim(line);
        if (!*s || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            snprintf(err, err_len, "%s:%d: expected \"key = value\"", path, lineno);
            ret = -1;
            break;
        }
        *eq = '\0';
        if ((ret = cb(opaque, trim(s), trim(eq + 1), lineno)) < 0) {
            snprintf(err, err_len, "%s:%d: bad value for \"%s\"", path, lineno, trim(s));
            break;
        }
    }
    fclose(f);
    return ret;
}

static int conf_kv(void *opaque, const char *k, const char *v, int lineno)
{
    ad_conf *conf = opaque;

    if (!strcmp(k, "address")) {
        const char *colon = strrchr(v, ':');
        if (!colon)
            return -1;
        av_free(conf->host);
        conf->host = av_strndup(v, colon - v);
        conf->port = atoi(colon + 1);
        if (conf->port <= 0 || conf->port > 65535)
            return -1;
    } else if (!strcmp(k, "folder")) {
        av_free(conf->folder);
        conf->folder = expand_home(v);
    } else if (!strcmp(k, "pattern")) {
        char err[256];
        if (ad_pattern_check(v, err, sizeof(err)) < 0)
            return -1;
        av_free(conf->pattern);
        conf->pattern = av_strdup(v);
    } else if (!strcmp(k, "retries")) {
        conf->retries = atoi(v);
        if (conf->retries < 0)
            return -1;
    } else if (!strcmp(k, "device")) {
        av_free(conf->device);
        conf->device = expand_home(v);
    } else if (!strcmp(k, "drives")) {
        char *copy = av_strdup(v), *save = NULL;
        for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *p = expand_home(trim(t));
            if (p && p[0])
                ad_strv_add(&conf->drives, &conf->nb_drives, p);
            av_free(p);
        }
        av_free(copy);
    } else if (!strcmp(k, "udev")) {
        conf->udev = truthy(v);
    } else if (!strcmp(k, "contact")) {
        av_free(conf->contact);
        conf->contact = av_strdup(v);
    } else if (!strncmp(k, "offset.", 7) && k[7]) {
        char *end = NULL;
        long o = strtol(v, &end, 10);
        if (!end || *end)
            return -1;
        add_offset(conf, k + 7, o, 1);
    } else {
        fprintf(stderr, "audiodump.conf:%d: unknown key \"%s\", ignored\n", lineno, k);
    }
    return 0;
}

static int offsets_kv(void *opaque, const char *k, const char *v, int lineno)
{
    char *end = NULL;
    long o = strtol(v, &end, 10);
    if (end && !*end)
        add_offset(opaque, k, o, 0);
    return 0;
}

int ad_conf_load(ad_conf *conf, const char *path, char *err, size_t err_len)
{
    memset(conf, 0, sizeof(*conf));

    const char *dir = getenv("AUDIODUMP_CONFIG_DIR");
    if (dir && dir[0]) {
        conf->dir = av_strdup(dir);
    } else {
        const char *xdg = getenv("XDG_CONFIG_HOME");
        if (xdg && xdg[0])
            conf->dir = av_asprintf("%s/audiodump", xdg);
        else
            conf->dir = av_asprintf("%s/.config/audiodump", getenv("HOME") ? getenv("HOME") : ".");
    }

    conf->path = path ? av_strdup(path) : av_asprintf("%s/audiodump.conf", conf->dir);
    conf->host = av_strdup("127.0.0.1");
    conf->port = 5040;
    conf->folder = expand_home("~/Music/Rips");
    conf->pattern = av_strdup(AD_DEFAULT_PATTERN);
    conf->retries = 10;
    conf->device = av_strdup("/dev/sr0");
    conf->udev = 1;

    if (read_kv(conf->path, conf_kv, conf, !!path, err, err_len) < 0)
        return -1;

    char *op = av_asprintf("%s/offsets", conf->dir);
    read_kv(op, offsets_kv, conf, 0, err, err_len);
    av_free(op);
    return 0;
}

void ad_conf_free(ad_conf *conf)
{
    av_freep(&conf->dir);
    av_freep(&conf->path);
    av_freep(&conf->host);
    av_freep(&conf->folder);
    av_freep(&conf->pattern);
    av_freep(&conf->device);
    av_freep(&conf->contact);
    ad_strv_free(&conf->drives, &conf->nb_drives);
    for (int i = 0; i < conf->nb_offsets; i++)
        av_free(conf->offsets[i].model);
    av_freep(&conf->offsets);
    conf->nb_offsets = 0;
}

int ad_drive_model(const char *dev, char *buf, size_t len)
{
    CdIo_t *cdio = ad_open_dev(dev);
    if (!cdio)
        return -1;
    cdio_hwinfo_t hw;
    int ok = cdio_get_hwinfo(cdio, &hw);
    cdio_destroy(cdio);
    if (!ok)
        return -1;
    char vendor[16], model[24];
    av_strlcpy(vendor, hw.psz_vendor, sizeof(vendor));
    av_strlcpy(model, hw.psz_model, sizeof(model));
    snprintf(buf, len, "%s %s", trim(vendor), trim(model));
    return 0;
}

int ad_conf_model_offset(ad_conf *conf, const char *model, int *offset)
{
    int ret = -1;
    pthread_mutex_lock(&offsets_lock);
    for (int i = 0; i < conf->nb_offsets; i++) {
        if (!strcmp(conf->offsets[i].model, model)) {
            *offset = conf->offsets[i].offset;
            ret = 0;
        }
    }
    pthread_mutex_unlock(&offsets_lock);
    return ret;
}

int ad_conf_drive_offset(ad_conf *conf, const char *dev, int *offset)
{
    char model[128];
    if (ad_drive_model(dev, model, sizeof(model)) < 0)
        return -1;
    return ad_conf_model_offset(conf, model, offset);
}

int ad_conf_store_offset(ad_conf *conf, const char *model, int offset)
{
    pthread_mutex_lock(&offsets_lock);
    add_offset(conf, model, offset, 0);

    mkdir(conf->dir, 0700);
    char *path = av_asprintf("%s/offsets", conf->dir);
    char *tmp = av_asprintf("%s/offsets.tmp", conf->dir);
    int ret = -1;
    FILE *f = tmp ? fopen(tmp, "w") : NULL;
    if (f) {
        fprintf(f, "# Read offsets audiodump found, per drive model\n");
        for (int i = 0; i < conf->nb_offsets; i++)
            if (!conf->offsets[i].by_hand || !strcmp(conf->offsets[i].model, model))
                fprintf(f, "%s = %d\n", conf->offsets[i].model,
                        !strcmp(conf->offsets[i].model, model) ? offset : conf->offsets[i].offset);
        if (!fclose(f) && !rename(tmp, path))
            ret = 0;
    }
    av_free(path);
    av_free(tmp);
    pthread_mutex_unlock(&offsets_lock);
    return ret;
}

int ad_conf_token(ad_conf *conf, char *token, size_t len, char *err, size_t err_len)
{
    char *path = av_asprintf("%s/token", conf->dir);
    if (!path)
        return -1;

    char *s = ad_read_file(path, NULL);
    if (s) {
        av_strlcpy(token, trim(s), len);
        av_free(s);
        av_free(path);
        if (strlen(token) < 16) {
            snprintf(err, err_len, "the token in %s/token is too short", conf->dir);
            return -1;
        }
        return 0;
    }

    uint8_t raw[24];
    if (getrandom(raw, sizeof(raw), 0) != sizeof(raw)) {
        snprintf(err, err_len, "no randomness for a token");
        av_free(path);
        return -1;
    }
    for (int i = 0; i < sizeof(raw) && 2 * i + 2 < len; i++)
        snprintf(token + 2 * i, 3, "%02x", raw[i]);

    mkdir(conf->dir, 0700);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || dprintf(fd, "%s\n", token) < 0) {
        snprintf(err, err_len, "can't write %s: %s", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        av_free(path);
        return -1;
    }
    close(fd);
    fprintf(stderr, "audiodump: made a new API token in %s\n", path);
    av_free(path);
    return 0;
}
