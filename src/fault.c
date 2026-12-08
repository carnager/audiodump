/*
 * This file is part of audiodump.
 */

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#include <libavutil/mem.h>

#include "fault.h"

#define MAX_FAULTS 32

typedef struct Fault {
    int flip;      /* Alter rather than fail */
    lsn_t lsn;
    int times;     /* -1: always */
} Fault;

typedef struct FaultSource {
    cdrom_drive_t *drive;
    long (*read_audio)(cdrom_drive_t *d, void *p, lsn_t begin, long sectors);
    Fault faults[MAX_FAULTS];
    int nb_faults;
    int slow_ms;
    unsigned seed;
    struct FaultSource *next;
} FaultSource;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FaultSource *sources = NULL;

static FaultSource *find(cdrom_drive_t *d)
{
    for (FaultSource *s = sources; s; s = s->next)
        if (s->drive == d)
            return s;
    return NULL;
}

/* What libcdio's read_blocks logs when it gives up on a sector, so that
 * the rip counts and logs the error as it would on a drive */
static void log_error(cdrom_drive_t *d, lsn_t lsn)
{
    if (d->errordest != CDDA_MESSAGE_LOGIT)
        return;
    char msg[96];
    snprintf(msg, sizeof(msg), "010: Unable to access sector %ld: skipping...\n", (long)lsn);
    size_t old = d->errorbuf ? strlen(d->errorbuf) : 0;
    char *buf = realloc(d->errorbuf, old + strlen(msg) + 1);
    if (!buf)
        return;
    memcpy(buf + old, msg, strlen(msg) + 1);
    d->errorbuf = buf;
}

static long faulty_read(cdrom_drive_t *d, void *p, lsn_t begin, long sectors)
{
    pthread_mutex_lock(&lock);
    FaultSource *s = find(d);
    pthread_mutex_unlock(&lock);
    if (!s)
        return -1;

    if (s->slow_ms) {
        struct timespec ts = { s->slow_ms / 1000, (s->slow_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }

    /* A drive returns what it read before a sector it can't read, and
     * fails only when that sector comes first */
    pthread_mutex_lock(&lock);
    for (int i = 0; i < s->nb_faults; i++) {
        Fault *f = &s->faults[i];
        if (f->flip || !f->times || f->lsn < begin || f->lsn >= begin + sectors)
            continue;
        /* Every read that meets the sector counts as one of its failures */
        if (f->times > 0)
            f->times--;
        if (f->lsn == begin) {
            pthread_mutex_unlock(&lock);
            log_error(d, begin);
            return -10;
        }
        sectors = f->lsn - begin;
    }
    pthread_mutex_unlock(&lock);

    long ret = s->read_audio(d, p, begin, sectors);
    if (ret <= 0)
        return ret;

    pthread_mutex_lock(&lock);
    for (int i = 0; i < s->nb_faults; i++) {
        Fault *f = &s->faults[i];
        if (!p || !f->flip || !f->times || f->lsn < begin || f->lsn >= begin + ret)
            continue;
        if (f->times > 0)
            f->times--;
        uint8_t *frame = (uint8_t *)p + (f->lsn - begin) * CDIO_CD_FRAMESIZE_RAW;
        for (int j = 0; j < 64; j++)
            frame[(rand_r(&s->seed) % (CDIO_CD_FRAMESIZE_RAW / 2)) * 2] ^= 1 + (rand_r(&s->seed) & 0x7f);
    }
    pthread_mutex_unlock(&lock);

    return ret;
}

void ad_fault_install(cdrom_drive_t *drive, const char *spec)
{
    if (!spec || !spec[0] || !drive)
        return;

    FaultSource *s = av_mallocz(sizeof(*s));
    if (!s)
        return;
    s->drive = drive;
    s->read_audio = drive->read_audio;
    s->seed = 1234;

    char *copy = av_strdup(spec), *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strncmp(tok, "slow=", 5)) {
            s->slow_ms = atoi(tok + 5);
        } else if ((!strncmp(tok, "fail@", 5) || !strncmp(tok, "flip@", 5)) &&
                   s->nb_faults < MAX_FAULTS) {
            Fault *f = &s->faults[s->nb_faults++];
            f->flip = tok[1] == 'l';
            char *end = NULL;
            f->lsn = strtol(tok + 5, &end, 10);
            f->times = (end && *end == 'x') ? atoi(end + 1) : -1;
        }
    }
    av_free(copy);

    pthread_mutex_lock(&lock);
    s->next = sources;
    sources = s;
    drive->read_audio = faulty_read;
    pthread_mutex_unlock(&lock);
}

void ad_fault_uninstall(cdrom_drive_t *drive)
{
    pthread_mutex_lock(&lock);
    for (FaultSource **p = &sources; *p; p = &(*p)->next) {
        if ((*p)->drive == drive) {
            FaultSource *s = *p;
            drive->read_audio = s->read_audio;
            *p = s->next;
            av_free(s);
            break;
        }
    }
    pthread_mutex_unlock(&lock);
}
