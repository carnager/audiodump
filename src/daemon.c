/*
 * This file is part of audiodump.
 *
 * audiodump is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * The daemon: the HTTP API at /api/v1, rips as jobs queued per drive, the
 * drives watched with udev, and server-sent events.
 *
 * Threads: libmicrohttpd's, one per connection; one worker per drive, which
 * runs that drive's jobs one after another; one watching udev; the main
 * thread waits for SIGINT or SIGTERM. One lock (state.lock) guards the
 * drives and the jobs; the event clients have their own (events.lock),
 * never taken before state.lock.
 */

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include <jansson.h>
#include <libudev.h>
#include <microhttpd.h>

#include <cdio/cdio.h>
#include <libavutil/avstring.h>
#include <libavutil/mem.h>

#include "daemon.h"
#include "disc.h"
#include "jsonout.h"
#include "naming.h"
#include "offset.h"
#include "release.h"
#include "rip.h"
#include "util.h"

#define API "/api/v1"
#define MAX_DRIVES 32
#define MAX_BODY (64 * 1024)
#define PROGRESS_INTERVAL_US 500000 /* At most twice a second per rip */
#define MAX_JOB_ERRORS 64

/* ------------------------------------------------------------------------ */
/* State */

enum job_kind { JOB_RIP, JOB_OFFSET };

enum job_state {
    JOB_QUEUED,
    JOB_RUNNING, /* Reading or verifying, by the phase */
    JOB_DONE,
    JOB_FAILED,
    JOB_STOPPED,
};

enum track_state { TRACK_PENDING, TRACK_READING, TRACK_DONE, TRACK_INCOMPLETE };

typedef struct JobTrack {
    int number;
    int is_data;
    char *path;
    enum track_state state;
    int done, total, pass;
    int repeats;
    int errors;
    /* What paranoia met reading it: sectors it could not read, and ones it
     * gave up verifying and skipped (their audio may be wrong) */
    uint64_t read_errors, skips;
    uint64_t base_read_errors, base_skips; /* The rip's counts when it began */
    int have_checksums;
    uint32_t eac_crc, ar_v1, ar_v2;
    enum CRIPAccuDBStatus ar_status;
    int ar_confidence;     /* Of the entry this rip matched, else 0 */
    int ar_max_confidence; /* The most any entry has */
} JobTrack;

struct Drive;

typedef struct Job {
    int id;
    enum job_kind kind;
    struct Drive *drive;
    enum job_state state;
    enum ad_state phase;
    atomic_int stop;
    int stop_requested;

    /* What was asked */
    char *release_id;
    int medium;
    char *folder;
    int retries;
    enum ad_pregap_action pregap[AD_MAX_TRACKS + 1];

    time_t created, started, finished;
    int64_t last_progress;

    /* What became of it */
    char *album, *album_artist, *fit_note;
    int medium_used;
    JobTrack *tracks;
    int nb_tracks;
    int current;            /* The track being read, 0 if none */
    int total_errors;
    char **errors;          /* What the rip logged as errors */
    int nb_errors;
    char *error;            /* Why it failed */
    char *out_folder, *log_path, *cue_path, *cover_path;

    /* Offset jobs */
    int offset_found, offset, offset_confidence;
} Job;

typedef struct DiscRef {
    ad_disc_info info;
    json_t *json;
    atomic_int refs;
} DiscRef;

typedef struct Drive {
    char *id;
    char *dev;
    char *model;
    char *syspath;          /* udev's, NULL for images and drives from the config */
    int is_image;

    DiscRef *disc;          /* NULL: no disc, or none readable */
    int stale;              /* The disc changed while busy: read it again when idle */

    Job *running;
    Job **queue;
    int nb_queue;
    pthread_cond_t cond;
    pthread_t worker;
    int have_worker;
} Drive;

static struct {
    pthread_mutex_t lock;
    ad_conf *conf;
    char token[128];
    atomic_int quit;

    Drive *drives[MAX_DRIVES];
    int nb_drives;

    Job **jobs;
    int nb_jobs;
    int next_job_id;
} state = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* ------------------------------------------------------------------------ */
/* Server-sent events */

typedef struct EventClient {
    char *buf;
    size_t len, size;
    int gone;
    struct EventClient *next;
} EventClient;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    EventClient *clients;
} events = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL };

static void client_append(EventClient *c, const char *s, size_t n)
{
    if (c->len + n > c->size) {
        size_t size = FFMAX(c->size * 2, c->len + n + 4096);
        /* A client that reads nothing for long is dropped rather than
         * buffered for without end */
        if (size > 8 * 1024 * 1024) {
            c->gone = 1;
            return;
        }
        char *b = av_realloc(c->buf, size);
        if (!b) {
            c->gone = 1;
            return;
        }
        c->buf = b;
        c->size = size;
    }
    memcpy(c->buf + c->len, s, n);
    c->len += n;
}

/* Sends an event to every client; takes j */
static void emit(const char *type, json_t *j)
{
    char *data = json_dumps(j, JSON_COMPACT | JSON_PRESERVE_ORDER);
    json_decref(j);
    if (!data)
        return;
    char *msg = av_asprintf("event: %s\ndata: %s\n\n", type, data);
    free(data);
    if (!msg)
        return;
    size_t n = strlen(msg);

    pthread_mutex_lock(&events.lock);
    for (EventClient *c = events.clients; c; c = c->next)
        if (!c->gone)
            client_append(c, msg, n);
    pthread_cond_broadcast(&events.cond);
    pthread_mutex_unlock(&events.lock);
    av_free(msg);
}

static ssize_t events_read(void *cls, uint64_t pos, char *out, size_t max)
{
    EventClient *c = cls;
    pthread_mutex_lock(&events.lock);
    while (!c->len && !c->gone && !atomic_load(&state.quit)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 15;
        if (pthread_cond_timedwait(&events.cond, &events.lock, &ts) == ETIMEDOUT &&
            !c->len) {
            /* A comment now and then, so proxies keep the stream open
             * and a client gone away is noticed */
            client_append(c, ": ping\n\n", 8);
        }
    }
    if (c->gone || atomic_load(&state.quit)) {
        pthread_mutex_unlock(&events.lock);
        return MHD_CONTENT_READER_END_OF_STREAM;
    }
    size_t n = FFMIN(max, c->len);
    memcpy(out, c->buf, n);
    memmove(c->buf, c->buf + n, c->len - n);
    c->len -= n;
    pthread_mutex_unlock(&events.lock);
    return n;
}

static void events_free(void *cls)
{
    EventClient *c = cls;
    pthread_mutex_lock(&events.lock);
    for (EventClient **p = &events.clients; *p; p = &(*p)->next) {
        if (*p == c) {
            *p = c->next;
            break;
        }
    }
    pthread_mutex_unlock(&events.lock);
    av_free(c->buf);
    av_free(c);
}

/* ------------------------------------------------------------------------ */
/* JSON of the state; all with state.lock held */

static json_t *iso_time(time_t t)
{
    if (!t)
        return json_null();
    char buf[32];
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return json_string(buf);
}

static const char *job_state_name(const Job *j)
{
    switch (j->state) {
    case JOB_QUEUED:  return "queued";
    case JOB_RUNNING: return j->phase == AD_STATE_VERIFYING ? "verifying" : "reading";
    case JOB_DONE:    return "done";
    case JOB_FAILED:  return "failed";
    case JOB_STOPPED: return "stopped";
    }
    return "unknown";
}

static const char *phase_name(enum ad_state s)
{
    switch (s) {
    case AD_STATE_STARTING:  return "starting";
    case AD_STATE_READING:   return "reading";
    case AD_STATE_VERIFYING: return "verifying";
    case AD_STATE_FINISHING: return "finishing";
    }
    return "unknown";
}

static const char *ar_status_name(enum CRIPAccuDBStatus s)
{
    switch (s) {
    case CYANRIP_ACCUDB_DISABLED:  return "disabled";
    case CYANRIP_ACCUDB_NOT_FOUND: return "not_found";
    case CYANRIP_ACCUDB_ERROR:     return "error";
    case CYANRIP_ACCUDB_MISMATCH:  return "mismatch";
    case CYANRIP_ACCUDB_FOUND:     return "match";
    }
    return "unknown";
}

static const char *track_state_name(enum track_state s)
{
    switch (s) {
    case TRACK_PENDING:    return "pending";
    case TRACK_READING:    return "reading";
    case TRACK_DONE:       return "done";
    case TRACK_INCOMPLETE: return "incomplete";
    }
    return "unknown";
}

static json_t *hex32(uint32_t v)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%08X", v);
    return json_string(buf);
}

static json_t *job_track_json(const JobTrack *t)
{
    json_t *j = json_object();
    json_object_set_new(j, "number", json_integer(t->number));
    json_object_set_new(j, "data", json_boolean(t->is_data));
    json_object_set_new(j, "state", json_string(track_state_name(t->state)));
    json_object_set_new(j, "pass", json_integer(t->pass));
    json_t *p = json_object();
    json_object_set_new(p, "done", json_integer(t->done));
    json_object_set_new(p, "total", json_integer(t->total));
    json_object_set_new(j, "progress", p);
    json_object_set_new(j, "repeats", json_integer(t->repeats));
    json_object_set_new(j, "errors", json_integer(t->errors));
    json_object_set_new(j, "read_errors", json_integer(t->read_errors));
    json_object_set_new(j, "skips", json_integer(t->skips));
    json_object_set_new(j, "file", t->state == TRACK_DONE ? ad_json_str(t->path) : json_null());
    if (t->have_checksums && !t->is_data) {
        json_t *c = json_object();
        json_object_set_new(c, "eac_crc32", hex32(t->eac_crc));
        json_object_set_new(c, "accurip_v1", hex32(t->ar_v1));
        json_object_set_new(c, "accurip_v2", hex32(t->ar_v2));
        json_object_set_new(j, "checksums", c);
        json_t *a = json_object();
        json_object_set_new(a, "status", json_string(ar_status_name(t->ar_status)));
        json_object_set_new(a, "confidence", json_integer(t->ar_confidence));
        json_object_set_new(a, "max_confidence", json_integer(t->ar_max_confidence));
        json_object_set_new(j, "accurip", a);
    } else {
        json_object_set_new(j, "checksums", json_null());
        json_object_set_new(j, "accurip", json_null());
    }
    return j;
}

static json_t *job_json(const Job *job, int with_tracks)
{
    json_t *j = json_object();
    json_object_set_new(j, "id", json_integer(job->id));
    json_object_set_new(j, "kind", json_string(job->kind == JOB_RIP ? "rip" : "offset"));
    json_object_set_new(j, "drive", json_string(job->drive->id));
    json_object_set_new(j, "state", json_string(job_state_name(job)));
    json_object_set_new(j, "phase", job->state == JOB_RUNNING ?
                        json_string(phase_name(job->phase)) : json_null());
    json_object_set_new(j, "stopping", json_boolean(job->stop_requested &&
                                                    job->state == JOB_RUNNING));
    json_object_set_new(j, "created", iso_time(job->created));
    json_object_set_new(j, "started", iso_time(job->started));
    json_object_set_new(j, "finished", iso_time(job->finished));
    json_object_set_new(j, "error", ad_json_str(job->error));

    if (job->kind == JOB_OFFSET) {
        if (job->state == JOB_DONE) {
            json_object_set_new(j, "offset", json_integer(job->offset));
            json_object_set_new(j, "confidence", json_integer(job->offset_confidence));
        } else {
            json_object_set_new(j, "offset", json_null());
            json_object_set_new(j, "confidence", json_null());
        }
        return j;
    }

    json_object_set_new(j, "release", ad_json_str(job->release_id));
    json_object_set_new(j, "medium", job->medium_used ? json_integer(job->medium_used) :
                        job->medium ? json_integer(job->medium) : json_null());
    json_object_set_new(j, "fit", ad_json_str(job->fit_note));
    json_object_set_new(j, "album", ad_json_str(job->album));
    json_object_set_new(j, "album_artist", ad_json_str(job->album_artist));
    json_object_set_new(j, "retries", json_integer(job->retries));
    json_object_set_new(j, "track", job->current ? json_integer(job->current) : json_null());
    int done = 0;
    for (int i = 0; i < job->nb_tracks; i++)
        done += job->tracks[i].state == TRACK_DONE;
    json_object_set_new(j, "tracks_done", json_integer(done));
    json_object_set_new(j, "tracks_total", json_integer(job->nb_tracks));
    json_object_set_new(j, "errors", json_integer(job->total_errors));
    uint64_t skips = 0, read_errors = 0;
    for (int i = 0; i < job->nb_tracks; i++) {
        skips += job->tracks[i].skips;
        read_errors += job->tracks[i].read_errors;
    }
    json_object_set_new(j, "read_errors", json_integer(read_errors));
    json_object_set_new(j, "skips", json_integer(skips));

    if (with_tracks) {
        json_t *tr = json_array();
        for (int i = 0; i < job->nb_tracks; i++)
            json_array_append_new(tr, job_track_json(&job->tracks[i]));
        json_object_set_new(j, "tracks", tr);

        json_t *msgs = json_array();
        for (int i = 0; i < job->nb_errors; i++)
            json_array_append_new(msgs, json_string(job->errors[i]));
        json_object_set_new(j, "messages", msgs);
    }

    json_object_set_new(j, "folder", ad_json_str(job->out_folder ? job->out_folder : job->folder));
    if (job->state == JOB_DONE || job->state == JOB_FAILED || job->state == JOB_STOPPED) {
        json_t *files = json_array();
        for (int i = 0; i < job->nb_tracks; i++)
            if (job->tracks[i].state == TRACK_DONE && job->tracks[i].path)
                json_array_append_new(files, json_string(job->tracks[i].path));
        const char *extra[] = { job->cue_path, job->log_path, job->cover_path };
        for (int i = 0; i < 3; i++)
            if (extra[i] && ad_path_exists(extra[i]))
                json_array_append_new(files, json_string(extra[i]));
        json_object_set_new(j, "files", files);
        json_object_set_new(j, "log", ad_json_str(job->log_path));
    } else {
        json_object_set_new(j, "files", json_null());
        json_object_set_new(j, "log", ad_json_str(job->log_path));
    }
    return j;
}

static json_t *drive_json(const Drive *d)
{
    json_t *j = json_object();
    json_object_set_new(j, "id", json_string(d->id));
    json_object_set_new(j, "device", json_string(d->dev));
    json_object_set_new(j, "image", json_boolean(d->is_image));
    json_object_set_new(j, "model", ad_json_str(d->model));

    int off;
    if (d->is_image) {
        json_object_set_new(j, "offset", json_integer(0));
    } else if (d->model && ad_conf_model_offset(state.conf, d->model, &off) == 0) {
        json_object_set_new(j, "offset", json_integer(off));
    } else {
        json_object_set_new(j, "offset", json_null());
    }

    json_object_set_new(j, "busy", json_boolean(d->running != NULL));
    json_object_set_new(j, "job", d->running ? json_integer(d->running->id) : json_null());
    json_t *q = json_array();
    for (int i = 0; i < d->nb_queue; i++)
        json_array_append_new(q, json_integer(d->queue[i]->id));
    json_object_set_new(j, "queue", q);
    json_object_set_new(j, "disc", d->disc ? json_deep_copy(d->disc->json) : json_null());
    return j;
}

/* ------------------------------------------------------------------------ */
/* Drives and their discs */

static void disc_unref(DiscRef **ref)
{
    DiscRef *r = *ref;
    *ref = NULL;
    if (r && atomic_fetch_sub(&r->refs, 1) == 1) {
        ad_disc_info_free(&r->info);
        json_decref(r->json);
        av_free(r);
    }
}

static DiscRef *disc_ref(DiscRef *r)
{
    if (r)
        atomic_fetch_add(&r->refs, 1);
    return r;
}

static Drive *find_drive(const char *id)
{
    for (int i = 0; i < state.nb_drives; i++)
        if (!strcmp(state.drives[i]->id, id))
            return state.drives[i];
    return NULL;
}

static Drive *find_drive_dev(const char *dev)
{
    for (int i = 0; i < state.nb_drives; i++)
        if (!strcmp(state.drives[i]->dev, dev))
            return state.drives[i];
    return NULL;
}

static json_t *disc_event(const Drive *d)
{
    json_t *j = json_object();
    json_object_set_new(j, "drive", json_string(d->id));
    json_object_set_new(j, "present", json_boolean(d->disc != NULL));
    json_object_set_new(j, "disc", d->disc ? json_deep_copy(d->disc->json) : json_null());
    return j;
}

/* Reads the disc in the drive again, unless the drive is busy; tells the
 * clients when it is another disc than before */
static void drive_refresh(Drive *d, int force_event)
{
    pthread_mutex_lock(&state.lock);
    if (d->running) {
        d->stale = 1;
        pthread_mutex_unlock(&state.lock);
        return;
    }
    d->stale = 0;
    char *dev = av_strdup(d->dev);
    pthread_mutex_unlock(&state.lock);

    DiscRef *r = av_mallocz(sizeof(*r));
    char err[256];
    if (r && ad_disc_info_read(dev, &r->info, err, sizeof(err)) == 0) {
        r->json = ad_json_disc(&r->info);
        atomic_init(&r->refs, 1);
    } else {
        av_freep(&r);
    }
    av_free(dev);

    pthread_mutex_lock(&state.lock);
    int changed = (!r) != (!d->disc) ||
                  (r && d->disc && strcmp(r->info.discid, d->disc->info.discid));
    disc_unref(&d->disc);
    d->disc = r;
    json_t *ev = (changed || force_event) ? disc_event(d) : NULL;
    pthread_mutex_unlock(&state.lock);

    if (ev) {
        fprintf(stderr, "Drive %s: %s\n", d->id, r ? r->info.discid : "no disc");
        emit("disc", ev);
    }
}

static void drive_gone(Drive *d)
{
    pthread_mutex_lock(&state.lock);
    int had = d->disc != NULL;
    disc_unref(&d->disc);
    json_t *ev = had ? disc_event(d) : NULL;
    pthread_mutex_unlock(&state.lock);
    if (ev) {
        fprintf(stderr, "Drive %s: disc out\n", d->id);
        emit("disc", ev);
    }
}

static void *drive_worker(void *arg);

/* An ID from the device's name, made unique */
static char *drive_id_for(const char *dev)
{
    const char *base = strrchr(dev, '/');
    base = base ? base + 1 : dev;
    char *id = av_strdup(base);
    char *dot = strrchr(id, '.');
    if (dot && dot != id)
        *dot = '\0';
    for (char *p = id; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_'))
            *p = '_';
    if (!find_drive(id))
        return id;
    for (int n = 2;; n++) {
        char *alt = av_asprintf("%s-%d", id, n);
        if (!find_drive(alt)) {
            av_free(id);
            return alt;
        }
        av_free(alt);
    }
}

static Drive *add_drive(const char *dev, const char *syspath)
{
    pthread_mutex_lock(&state.lock);
    Drive *d = find_drive_dev(dev);
    if (d || state.nb_drives >= MAX_DRIVES) {
        pthread_mutex_unlock(&state.lock);
        return d;
    }
    d = av_mallocz(sizeof(*d));
    d->dev = av_strdup(dev);
    d->id = drive_id_for(dev);
    d->syspath = syspath ? av_strdup(syspath) : NULL;
    d->is_image = ad_dev_is_image(dev);
    pthread_cond_init(&d->cond, NULL);
    state.drives[state.nb_drives++] = d;
    pthread_mutex_unlock(&state.lock);

    char model[128];
    if (d->is_image) {
        d->model = av_strdup("disc image");
    } else if (ad_drive_model(dev, model, sizeof(model)) == 0) {
        pthread_mutex_lock(&state.lock);
        d->model = av_strdup(model);
        pthread_mutex_unlock(&state.lock);
    }

    if (!pthread_create(&d->worker, NULL, drive_worker, d))
        d->have_worker = 1;
    fprintf(stderr, "Drive %s: %s%s%s\n", d->id, dev, d->model ? ", " : "",
            d->model ? d->model : "");
    drive_refresh(d, 0);
    return d;
}

/* ------------------------------------------------------------------------ */
/* udev */

static int udev_pipe[2] = { -1, -1 };

static int is_cdrom(struct udev_device *dev)
{
    const char *v = udev_device_get_property_value(dev, "ID_CDROM");
    return v && !strcmp(v, "1");
}

static void udev_enumerate_drives(struct udev *udev)
{
    struct udev_enumerate *e = udev_enumerate_new(udev);
    if (!e)
        return;
    udev_enumerate_add_match_subsystem(e, "block");
    udev_enumerate_add_match_property(e, "ID_CDROM", "1");
    udev_enumerate_scan_devices(e);
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(e)) {
        const char *sys = udev_list_entry_get_name(entry);
        struct udev_device *dev = udev_device_new_from_syspath(udev, sys);
        if (!dev)
            continue;
        const char *node = udev_device_get_devnode(dev);
        if (node && is_cdrom(dev))
            add_drive(node, sys);
        udev_device_unref(dev);
    }
    udev_enumerate_unref(e);
}

static void *udev_thread(void *arg)
{
    struct udev_monitor *mon = arg;
    int fd = udev_monitor_get_fd(mon);
    while (!atomic_load(&state.quit)) {
        struct pollfd fds[2] = { { fd, POLLIN, 0 }, { udev_pipe[0], POLLIN, 0 } };
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[1].revents)
            break;
        if (!(fds[0].revents & POLLIN))
            continue;
        struct udev_device *dev = udev_monitor_receive_device(mon);
        if (!dev)
            continue;
        const char *action = udev_device_get_action(dev);
        const char *node = udev_device_get_devnode(dev);
        if (node && action && is_cdrom(dev)) {
            pthread_mutex_lock(&state.lock);
            Drive *d = find_drive_dev(node);
            pthread_mutex_unlock(&state.lock);
            if (!d && !strcmp(action, "add")) {
                add_drive(node, udev_device_get_syspath(dev));
            } else if (d && !strcmp(action, "remove")) {
                drive_gone(d);
            } else if (d && !strcmp(action, "change")) {
                const char *media = udev_device_get_property_value(dev, "ID_CDROM_MEDIA");
                if (media && !strcmp(media, "1"))
                    drive_refresh(d, 0);
                else
                    drive_gone(d);
            }
        }
        udev_device_unref(dev);
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Jobs */

static Job *find_job(int id)
{
    for (int i = 0; i < state.nb_jobs; i++)
        if (state.jobs[i]->id == id)
            return state.jobs[i];
    return NULL;
}

static void job_add_error(Job *job, const char *msg)
{
    if (!msg || !msg[0])
        return;
    if (job->nb_errors >= MAX_JOB_ERRORS) {
        if (job->nb_errors == MAX_JOB_ERRORS)
            ad_strv_add(&job->errors, &job->nb_errors, "(more errors are in the log)");
        return;
    }
    ad_strv_add(&job->errors, &job->nb_errors, msg);
}

/* Copies what a track's results are into the job */
static void copy_track(JobTrack *jt, const ad_track *t, const ad_ctx *ctx)
{
    jt->number = t->number;
    jt->is_data = t->track_is_data;
    if (t->path && (!jt->path || strcmp(jt->path, t->path))) {
        av_free(jt->path);
        jt->path = av_strdup(t->path);
    }
    jt->pass = t->pass;
    jt->done = t->progress_done;
    jt->total = t->progress_total;
    jt->errors = t->errors;
    jt->repeats = t->total_repeats;
    if (t->started) {
        jt->read_errors = ctx->paranoia_status[PARANOIA_CB_READERR] - jt->base_read_errors;
        jt->skips = ctx->paranoia_status[PARANOIA_CB_SKIP] - jt->base_skips;
    }
    if (t->computed_crcs) {
        jt->have_checksums = 1;
        jt->eac_crc = t->eac_crc;
        jt->ar_v1 = t->acurip_checksum_v1;
        jt->ar_v2 = t->acurip_checksum_v2;
        /* A lookup that failed is the disc's status, not the track's */
        jt->ar_status = t->ar_db_status == CYANRIP_ACCUDB_DISABLED ? ctx->ar_db_status :
                                                                      t->ar_db_status;
        jt->ar_max_confidence = t->ar_db_max_confidence;
        jt->ar_confidence = 0;
        for (int i = 0; i < t->ar_db_nb_entries; i++) {
            const CRIPAccuDBEntry *e = &t->ar_db_entries[i];
            if (e->checksum == t->acurip_checksum_v1 || e->checksum == t->acurip_checksum_v2 ||
                e->checksum_450 == t->acurip_checksum_v1_450)
                jt->ar_confidence = FFMAX(jt->ar_confidence, e->confidence);
        }
    }
}

/* The rip's tracks, once the layout is known */
static void job_init_tracks(Job *job, const ad_ctx *ctx)
{
    if (job->nb_tracks || !ctx->nb_tracks)
        return;
    job->tracks = av_calloc(ctx->nb_tracks, sizeof(*job->tracks));
    if (!job->tracks)
        return;
    job->nb_tracks = ctx->nb_tracks;
    for (int i = 0; i < ctx->nb_tracks; i++)
        copy_track(&job->tracks[i], &ctx->tracks[i], ctx);

    const char *album = dict_get(ctx->meta, "album");
    const char *artist = dict_get(ctx->meta, "album_artist");
    if (album && !ctx->placeholder_album)
        job->album = av_strdup(album);
    if (artist)
        job->album_artist = av_strdup(artist);
    if (ctx->fit_note[0])
        job->fit_note = av_strdup(ctx->fit_note);
    job->medium_used = ctx->release ? ctx->medium : 0;
    if (ctx->folder_path)
        job->out_folder = av_strdup(ctx->folder_path);
    if (ctx->log_path)
        job->log_path = av_strdup(ctx->log_path);
}

static void job_log(void *opaque, const char *text)
{
}

static void job_event(void *opaque, ad_ctx *ctx, enum ad_event ev,
                      ad_track *t, const char *msg)
{
    Job *job = opaque;
    json_t *out = NULL;
    const char *type = "rip";

    pthread_mutex_lock(&state.lock);

    if (job->kind == JOB_OFFSET) {
        if (ev == AD_EV_ERROR)
            job_add_error(job, msg);
        pthread_mutex_unlock(&state.lock);
        return;
    }

    int idx = t ? (int)(t - ctx->tracks) : -1;
    JobTrack *jt = (idx >= 0 && idx < job->nb_tracks) ? &job->tracks[idx] : NULL;

    switch (ev) {
    case AD_EV_STATE:
        if (ctx->state >= AD_STATE_READING)
            job_init_tracks(job, ctx);
        if (job->phase != ctx->state) {
            job->phase = ctx->state;
            out = job_json(job, 0);
        }
        break;
    case AD_EV_TRACK_START:
        job_init_tracks(job, ctx);
        jt = (idx >= 0 && idx < job->nb_tracks) ? &job->tracks[idx] : NULL;
        job->current = t->number;
        if (jt) {
            jt->base_read_errors = ctx->paranoia_status[PARANOIA_CB_READERR];
            jt->base_skips = ctx->paranoia_status[PARANOIA_CB_SKIP];
            copy_track(jt, t, ctx);
            jt->state = TRACK_READING;
        }
        out = job_json(job, 0);
        break;
    case AD_EV_PROGRESS: {
        if (jt)
            copy_track(jt, t, ctx);
        job->total_errors = ctx->total_error_count;
        int64_t now = ad_time_us();
        if (now - job->last_progress >= PROGRESS_INTERVAL_US ||
            t->progress_done == t->progress_total) {
            job->last_progress = now;
            out = json_object();
            json_object_set_new(out, "id", json_integer(job->id));
            json_object_set_new(out, "drive", json_string(job->drive->id));
            json_object_set_new(out, "state", json_string(job_state_name(job)));
            json_object_set_new(out, "track", json_integer(t->number));
            json_object_set_new(out, "pass", json_integer(t->pass));
            json_object_set_new(out, "done", json_integer(t->progress_done));
            json_object_set_new(out, "total", json_integer(t->progress_total));
            json_object_set_new(out, "errors", json_integer(t->errors));
            type = "progress";
        }
        break;
    }
    case AD_EV_TRACK_DONE:
        if (jt) {
            copy_track(jt, t, ctx);
            jt->state = t->done ? TRACK_DONE : TRACK_INCOMPLETE;
        }
        job->current = 0;
        job->total_errors = ctx->total_error_count;
        out = job_json(job, 0);
        break;
    case AD_EV_ERROR:
        job_add_error(job, msg);
        job->total_errors = ctx->total_error_count;
        break;
    }

    pthread_mutex_unlock(&state.lock);
    if (out)
        emit(type, out);
}

static char *expand_folder(const char *f)
{
    if (f[0] == '~' && (f[1] == '/' || !f[1])) {
        const char *home = getenv("HOME");
        return av_asprintf("%s%s", home ? home : "", f + 1);
    }
    return av_strdup(f);
}

static void run_rip(Job *job)
{
    Drive *d = job->drive;
    ad_release *release = NULL;
    char err[256];

    if (job->release_id &&
        ad_release_lookup(job->release_id, &release, err, sizeof(err)) < 0) {
        pthread_mutex_lock(&state.lock);
        job->state = JOB_FAILED;
        job->error = av_asprintf("release %s: %s", job->release_id, err);
        pthread_mutex_unlock(&state.lock);
        return;
    }

    ad_rip_opts opts = { 0 };
    ad_settings_default(&opts.settings);
    pthread_mutex_lock(&state.lock);
    opts.settings.dev_path = av_strdup(d->dev);
    opts.settings.folder = av_strdup(job->folder);
    opts.settings.pattern = av_strdup(state.conf->pattern);
    opts.settings.max_retries = job->retries;
    memcpy(opts.settings.pregap_action, job->pregap, sizeof(job->pregap));
    int off;
    if (d->is_image) {
        opts.settings.offset_set = 1;
    } else if (d->model && ad_conf_model_offset(state.conf, d->model, &off) == 0) {
        opts.settings.offset = off;
        opts.settings.offset_set = 1;
    }
    pthread_mutex_unlock(&state.lock);
    opts.release = release;
    opts.medium = job->medium;

    ad_callbacks cb = { .opaque = job, .log = job_log, .event = job_event };
    ad_ctx *ctx = NULL;
    enum ad_rip_result res = ad_rip_run(&opts, &cb, &job->stop, &ctx);

    pthread_mutex_lock(&state.lock);
    if (ctx) {
        job_init_tracks(job, ctx);
        for (int i = 0; i < job->nb_tracks && i < ctx->nb_tracks; i++) {
            copy_track(&job->tracks[i], &ctx->tracks[i], ctx);
            if (ctx->tracks[i].done)
                job->tracks[i].state = TRACK_DONE;
            else if (job->tracks[i].state == TRACK_READING)
                job->tracks[i].state = TRACK_INCOMPLETE;
        }
        job->total_errors = ctx->total_error_count;
        const char **dst[] = { (const char **)&job->out_folder, (const char **)&job->log_path,
                               (const char **)&job->cue_path, (const char **)&job->cover_path };
        const char *src[] = { ctx->folder_path, ctx->log_path, ctx->cue_path, ctx->cover_path };
        for (int i = 0; i < 4; i++) {
            if (src[i] && !*dst[i])
                *dst[i] = av_strdup(src[i]);
        }
    }
    job->current = 0;
    if (res == AD_RIP_OK) {
        job->state = JOB_DONE;
    } else if (res == AD_RIP_STOPPED) {
        job->state = JOB_STOPPED;
    } else {
        job->state = JOB_FAILED;
        if (!job->error)
            job->error = av_strdup(job->nb_errors ? job->errors[job->nb_errors - 1] :
                                   "the rip failed, see its log");
    }
    pthread_mutex_unlock(&state.lock);

    ad_rip_free(&ctx);
    ad_release_free(&release);
    av_free(opts.settings.dev_path);
    av_free(opts.settings.folder);
    av_free(opts.settings.pattern);
}

static void run_offset(Job *job)
{
    Drive *d = job->drive;
    pthread_mutex_lock(&state.lock);
    char *dev = av_strdup(d->dev);
    char *model = d->model ? av_strdup(d->model) : NULL;
    pthread_mutex_unlock(&state.lock);

    ad_callbacks cb = { .opaque = job, .log = job_log, .event = job_event };
    ad_offset_result res;
    ad_offset_find(dev, &cb, &job->stop, &res);

    int stored = !res.found || d->is_image || !model ||
                 ad_conf_store_offset(state.conf, model, res.offset) == 0;

    pthread_mutex_lock(&state.lock);
    if (atomic_load(&job->stop)) {
        job->state = JOB_STOPPED;
    } else if (!res.found) {
        job->state = JOB_FAILED;
        job->error = av_strdup(res.error[0] ? res.error : "no offset found");
    } else {
        job->state = JOB_DONE;
        job->offset_found = 1;
        job->offset = res.offset;
        job->offset_confidence = res.confidence;
        if (!stored)
            job->error = av_asprintf("found %+d, but could not keep it in %s/offsets",
                                     res.offset, state.conf->dir);
    }
    pthread_mutex_unlock(&state.lock);
    av_free(dev);
    av_free(model);
}

static void *drive_worker(void *arg)
{
    Drive *d = arg;
    for (;;) {
        pthread_mutex_lock(&state.lock);
        while (!d->nb_queue && !atomic_load(&state.quit))
            pthread_cond_wait(&d->cond, &state.lock);
        if (atomic_load(&state.quit)) {
            pthread_mutex_unlock(&state.lock);
            break;
        }
        Job *job = d->queue[0];
        memmove(d->queue, d->queue + 1, (d->nb_queue - 1) * sizeof(*d->queue));
        d->nb_queue--;
        d->running = job;
        job->state = JOB_RUNNING;
        job->phase = AD_STATE_STARTING;
        job->started = time(NULL);
        json_t *ev = job_json(job, 0);
        pthread_mutex_unlock(&state.lock);
        emit("rip", ev);
        fprintf(stderr, "Job %d (%s) on %s: started\n", job->id,
                job->kind == JOB_RIP ? "rip" : "offset", d->id);

        if (job->kind == JOB_RIP)
            run_rip(job);
        else
            run_offset(job);

        pthread_mutex_lock(&state.lock);
        job->finished = time(NULL);
        d->running = NULL;
        int stale = d->stale;
        ev = job_json(job, 0);
        fprintf(stderr, "Job %d on %s: %s%s%s\n", job->id, d->id, job_state_name(job),
                job->error ? ", " : "", job->error ? job->error : "");
        json_t *dev_ev = job->kind == JOB_OFFSET ? drive_json(d) : NULL;
        pthread_mutex_unlock(&state.lock);
        emit("rip", ev);
        if (dev_ev) {
            json_t *wrap = json_object();
            json_object_set_new(wrap, "drive", json_string(d->id));
            json_object_set_new(wrap, "offset", json_incref(json_object_get(dev_ev, "offset")));
            json_decref(dev_ev);
            emit("drive", wrap);
        }
        if (stale)
            drive_refresh(d, 0);
    }
    return NULL;
}

static Job *job_new(enum job_kind kind, Drive *d)
{
    Job *job = av_mallocz(sizeof(*job));
    if (!job)
        return NULL;
    job->id = ++state.next_job_id;
    job->kind = kind;
    job->drive = d;
    job->state = JOB_QUEUED;
    job->created = time(NULL);
    atomic_init(&job->stop, 0);
    return job;
}

/* With state.lock held */
static int job_enqueue(Job *job)
{
    Drive *d = job->drive;
    Job **q = av_realloc_array(d->queue, d->nb_queue + 1, sizeof(*q));
    Job **all = av_realloc_array(state.jobs, state.nb_jobs + 1, sizeof(*all));
    if (q)
        d->queue = q;
    if (all)
        state.jobs = all;
    if (!q || !all)
        return -1;
    d->queue[d->nb_queue++] = job;
    state.jobs[state.nb_jobs++] = job;
    pthread_cond_signal(&d->cond);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* HTTP */

typedef struct Request {
    char *body;
    size_t len;
    int too_large;
} Request;

static enum MHD_Result send_json(struct MHD_Connection *c, unsigned status, json_t *j)
{
    char *s = json_dumps(j, JSON_INDENT(2) | JSON_PRESERVE_ORDER);
    json_decref(j);
    if (!s)
        return MHD_NO;
    size_t n = strlen(s);
    char *body = malloc(n + 2);
    memcpy(body, s, n);
    body[n] = '\n';
    body[n + 1] = '\0';
    free(s);
    struct MHD_Response *r = MHD_create_response_from_buffer(n + 1, body, MHD_RESPMEM_MUST_FREE);
    MHD_add_response_header(r, "Content-Type", "application/json");
    MHD_add_response_header(r, "Cache-Control", "no-store");
    enum MHD_Result ret = MHD_queue_response(c, status, r);
    MHD_destroy_response(r);
    return ret;
}

static enum MHD_Result send_error(struct MHD_Connection *c, unsigned status, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    json_t *j = json_object();
    json_object_set_new(j, "error", json_string(msg));
    return send_json(c, status, j);
}

static int authorized(struct MHD_Connection *c)
{
    const char *h = MHD_lookup_connection_value(c, MHD_HEADER_KIND, "Authorization");
    if (!h || strncasecmp(h, "Bearer ", 7))
        return 0;
    h += 7;
    while (*h == ' ')
        h++;
    size_t a = strlen(h), b = strlen(state.token);
    /* Compares all of it, whatever differs, so timing tells nothing */
    unsigned diff = a != b;
    for (size_t i = 0; i < b; i++)
        diff |= (unsigned char)state.token[i] ^ (unsigned char)(i < a ? h[i] : 0);
    return !diff;
}

static enum MHD_Result unauthorized(struct MHD_Connection *c)
{
    json_t *j = json_object();
    json_object_set_new(j, "error", json_string("a valid \"Authorization: Bearer <token>\" is needed"));
    char *s = json_dumps(j, JSON_COMPACT);
    json_decref(j);
    struct MHD_Response *r = MHD_create_response_from_buffer(strlen(s), s, MHD_RESPMEM_MUST_FREE);
    MHD_add_response_header(r, "Content-Type", "application/json");
    MHD_add_response_header(r, "WWW-Authenticate", "Bearer realm=\"audiodump\"");
    enum MHD_Result ret = MHD_queue_response(c, MHD_HTTP_UNAUTHORIZED, r);
    MHD_destroy_response(r);
    return ret;
}

/* Splits the path after /api/v1 into at most 4 parts */
static int split_path(const char *url, char parts[4][128])
{
    if (strncmp(url, API, strlen(API)))
        return -1;
    url += strlen(API);
    int n = 0;
    while (*url) {
        while (*url == '/')
            url++;
        if (!*url)
            break;
        if (n == 4)
            return -1;
        const char *end = strchr(url, '/');
        size_t len = end ? (size_t)(end - url) : strlen(url);
        if (len >= sizeof(parts[0]))
            return -1;
        memcpy(parts[n], url, len);
        parts[n][len] = '\0';
        n++;
        url += len;
    }
    return n;
}

static enum MHD_Result get_drives(struct MHD_Connection *c)
{
    pthread_mutex_lock(&state.lock);
    json_t *arr = json_array();
    for (int i = 0; i < state.nb_drives; i++)
        json_array_append_new(arr, drive_json(state.drives[i]));
    pthread_mutex_unlock(&state.lock);
    json_t *j = json_object();
    json_object_set_new(j, "drives", arr);
    return send_json(c, MHD_HTTP_OK, j);
}

/* The disc in a drive, referenced, for the slow work done without the lock */
static DiscRef *drive_disc(Drive *d)
{
    pthread_mutex_lock(&state.lock);
    DiscRef *r = disc_ref(d->disc);
    pthread_mutex_unlock(&state.lock);
    return r;
}

static enum MHD_Result get_releases(struct MHD_Connection *c, Drive *d)
{
    DiscRef *disc = drive_disc(d);
    if (!disc)
        return send_error(c, MHD_HTTP_CONFLICT, "there is no disc in drive %s", d->id);
    char err[256];
    json_t *j = ad_json_releases_for_disc(&disc->info, err, sizeof(err));
    disc_unref(&disc);
    if (!j)
        return send_error(c, MHD_HTTP_BAD_GATEWAY, "MusicBrainz: %s", err);
    return send_json(c, MHD_HTTP_OK, j);
}

static enum MHD_Result get_fit(struct MHD_Connection *c, Drive *d)
{
    const char *mbid = MHD_lookup_connection_value(c, MHD_GET_ARGUMENT_KIND, "release");
    if (!mbid || !ad_is_mbid(mbid))
        return send_error(c, MHD_HTTP_BAD_REQUEST, "fit wants ?release=<MBID>");
    DiscRef *disc = drive_disc(d);
    if (!disc)
        return send_error(c, MHD_HTTP_CONFLICT, "there is no disc in drive %s", d->id);
    ad_release *r = NULL;
    char err[256];
    if (ad_release_lookup(mbid, &r, err, sizeof(err)) < 0) {
        disc_unref(&disc);
        return send_error(c, strstr(err, "not found") ? MHD_HTTP_NOT_FOUND : MHD_HTTP_BAD_GATEWAY,
                          "release %s: %s", mbid, err);
    }
    json_t *j = ad_json_fit(r, &disc->info);
    ad_release_free(&r);
    disc_unref(&disc);
    return send_json(c, MHD_HTTP_OK, j);
}

static enum MHD_Result post_eject(struct MHD_Connection *c, Drive *d)
{
    pthread_mutex_lock(&state.lock);
    int busy = d->running || d->nb_queue;
    char *dev = av_strdup(d->dev);
    int image = d->is_image;
    pthread_mutex_unlock(&state.lock);

    enum MHD_Result ret;
    if (image) {
        ret = send_error(c, MHD_HTTP_CONFLICT, "%s is a disc image, not a drive", d->id);
    } else if (busy) {
        ret = send_error(c, MHD_HTTP_CONFLICT, "drive %s is ripping; stop the rip first", d->id);
    } else {
        driver_return_code_t rc = cdio_eject_media_drive(dev);
        if (rc != DRIVER_OP_SUCCESS) {
            ret = send_error(c, MHD_HTTP_INTERNAL_SERVER_ERROR, "could not eject %s: %s",
                             d->id, cdio_driver_errmsg(rc));
        } else {
            drive_gone(d);
            json_t *j = json_object();
            json_object_set_new(j, "drive", json_string(d->id));
            json_object_set_new(j, "ejected", json_true());
            ret = send_json(c, MHD_HTTP_OK, j);
        }
    }
    av_free(dev);
    return ret;
}

static enum MHD_Result created(struct MHD_Connection *c, Job *job)
{
    pthread_mutex_lock(&state.lock);
    json_t *j = job_json(job, 1);
    json_t *ev = job_json(job, 0);
    pthread_mutex_unlock(&state.lock);
    emit("rip", ev);

    char *s = json_dumps(j, JSON_INDENT(2) | JSON_PRESERVE_ORDER);
    json_decref(j);
    struct MHD_Response *r = MHD_create_response_from_buffer(strlen(s), s, MHD_RESPMEM_MUST_FREE);
    MHD_add_response_header(r, "Content-Type", "application/json");
    char loc[64];
    snprintf(loc, sizeof(loc), API "/rips/%d", job->id);
    MHD_add_response_header(r, "Location", loc);
    enum MHD_Result ret = MHD_queue_response(c, MHD_HTTP_CREATED, r);
    MHD_destroy_response(r);
    return ret;
}

static enum MHD_Result post_offset(struct MHD_Connection *c, Drive *d)
{
    pthread_mutex_lock(&state.lock);
    if (!d->disc) {
        pthread_mutex_unlock(&state.lock);
        return send_error(c, MHD_HTTP_CONFLICT, "there is no disc in drive %s", d->id);
    }
    Job *job = job_new(JOB_OFFSET, d);
    if (!job || job_enqueue(job) < 0) {
        pthread_mutex_unlock(&state.lock);
        av_free(job);
        return send_error(c, MHD_HTTP_INTERNAL_SERVER_ERROR, "out of memory");
    }
    pthread_mutex_unlock(&state.lock);
    return created(c, job);
}

static enum MHD_Result post_rip(struct MHD_Connection *c, Request *req)
{
    if (req->too_large)
        return send_error(c, MHD_HTTP_CONTENT_TOO_LARGE, "the request is too large");
    json_error_t jerr;
    json_t *body = req->len ? json_loadb(req->body, req->len, 0, &jerr) : NULL;
    if (!json_is_object(body)) {
        json_decref(body);
        return send_error(c, MHD_HTTP_BAD_REQUEST, "POST /rips wants a JSON object: "
                          "{\"drive\", \"release\", \"medium\", \"folder\", \"retries\", \"pregap\"}");
    }

    enum MHD_Result ret;
    const char *drive_id = json_string_value(json_object_get(body, "drive"));
    json_t *jrel = json_object_get(body, "release");
    json_t *jmed = json_object_get(body, "medium");
    json_t *jfolder = json_object_get(body, "folder");
    json_t *jretries = json_object_get(body, "retries");
    json_t *jpregap = json_object_get(body, "pregap");
    const char *release = json_string_value(jrel);
    enum ad_pregap_action pregap[AD_MAX_TRACKS + 1] = { 0 };

#define BAD(...) do { ret = send_error(c, MHD_HTTP_BAD_REQUEST, __VA_ARGS__); goto end; } while (0)
    if (!drive_id)
        BAD("\"drive\" is needed: a drive's id from GET /drives");
    if (jrel && !json_is_null(jrel) && (!release || !ad_is_mbid(release)))
        BAD("\"release\" must be a MusicBrainz release ID");
    if (jmed && !json_is_null(jmed) && (!json_is_integer(jmed) || json_integer_value(jmed) < 1))
        BAD("\"medium\" must be a medium's position, from 1");
    if (jmed && json_is_integer(jmed) && !release)
        BAD("\"medium\" needs a \"release\"");
    if (jfolder && !json_is_null(jfolder) &&
        (!json_is_string(jfolder) || !json_string_value(jfolder)[0]))
        BAD("\"folder\" must be a path");
    if (jfolder && json_is_string(jfolder)) {
        const char *f = json_string_value(jfolder);
        if (f[0] != '/' && f[0] != '~')
            BAD("\"folder\" must be an absolute path");
    }
    if (jretries && !json_is_null(jretries) &&
        (!json_is_integer(jretries) || json_integer_value(jretries) < 0 ||
         json_integer_value(jretries) > 1000))
        BAD("\"retries\" must be a number of retries per frame");
    if (jpregap && !json_is_null(jpregap)) {
        if (!json_is_object(jpregap))
            BAD("\"pregap\" must be an object, track number to action: {\"2\": \"drop\"}");
        const char *k;
        json_t *v;
        json_object_foreach(jpregap, k, v) {
            char *end = NULL;
            long n = strtol(k, &end, 10);
            int a = json_is_string(v) ? ad_pregap_action_parse(json_string_value(v)) : -1;
            if (!end || *end || n < 1 || n > AD_MAX_TRACKS)
                BAD("\"pregap\": \"%s\" is no track number", k);
            if (a < 0)
                BAD("\"pregap\": the action for track %ld must be default, drop, merge or track", n);
            pregap[n - 1] = a;
        }
    }
#undef BAD

    pthread_mutex_lock(&state.lock);
    Drive *d = find_drive(drive_id);
    int off;
    if (!d) {
        pthread_mutex_unlock(&state.lock);
        ret = send_error(c, MHD_HTTP_NOT_FOUND, "there is no drive \"%s\"", drive_id);
        goto end;
    }
    if (!d->disc && !d->running && !d->nb_queue) {
        pthread_mutex_unlock(&state.lock);
        ret = send_error(c, MHD_HTTP_CONFLICT, "there is no disc in drive %s", d->id);
        goto end;
    }
    if (!d->is_image && !(d->model && ad_conf_model_offset(state.conf, d->model, &off) == 0)) {
        pthread_mutex_unlock(&state.lock);
        ret = send_error(c, MHD_HTTP_CONFLICT,
                         "the read offset of drive %s (%s) is not known: find it with "
                         "POST " API "/drives/%s/offset, or set offset.<model> in "
                         "audiodump.conf", d->id, d->model ? d->model : "model unknown", d->id);
        goto end;
    }

    Job *job = job_new(JOB_RIP, d);
    if (!job) {
        pthread_mutex_unlock(&state.lock);
        ret = send_error(c, MHD_HTTP_INTERNAL_SERVER_ERROR, "out of memory");
        goto end;
    }
    job->release_id = release ? av_strdup(release) : NULL;
    job->medium = json_is_integer(jmed) ? json_integer_value(jmed) : 0;
    job->folder = json_is_string(jfolder) ? expand_folder(json_string_value(jfolder)) :
                                            av_strdup(state.conf->folder);
    job->retries = json_is_integer(jretries) ? json_integer_value(jretries) : state.conf->retries;
    memcpy(job->pregap, pregap, sizeof(pregap));
    if (job_enqueue(job) < 0) {
        pthread_mutex_unlock(&state.lock);
        av_free(job);
        ret = send_error(c, MHD_HTTP_INTERNAL_SERVER_ERROR, "out of memory");
        goto end;
    }
    pthread_mutex_unlock(&state.lock);
    ret = created(c, job);

end:
    json_decref(body);
    return ret;
}

static enum MHD_Result get_rips(struct MHD_Connection *c)
{
    pthread_mutex_lock(&state.lock);
    json_t *arr = json_array();
    for (int i = 0; i < state.nb_jobs; i++)
        json_array_append_new(arr, job_json(state.jobs[i], 0));
    pthread_mutex_unlock(&state.lock);
    json_t *j = json_object();
    json_object_set_new(j, "rips", arr);
    return send_json(c, MHD_HTTP_OK, j);
}

static enum MHD_Result delete_rip(struct MHD_Connection *c, Job *job)
{
    pthread_mutex_lock(&state.lock);
    json_t *ev = NULL;
    if (job->state == JOB_QUEUED) {
        Drive *d = job->drive;
        for (int i = 0; i < d->nb_queue; i++) {
            if (d->queue[i] == job) {
                memmove(d->queue + i, d->queue + i + 1, (d->nb_queue - i - 1) * sizeof(*d->queue));
                d->nb_queue--;
                break;
            }
        }
        job->state = JOB_STOPPED;
        job->finished = time(NULL);
        ev = job_json(job, 0);
    } else if (job->state == JOB_RUNNING) {
        job->stop_requested = 1;
        atomic_store(&job->stop, 1);
        ev = job_json(job, 0);
    }
    json_t *j = job_json(job, 1);
    pthread_mutex_unlock(&state.lock);
    if (ev)
        emit("rip", ev);
    /* 202 while it stops at the next frame; the rip event says when it has */
    return send_json(c, ev && job->state == JOB_RUNNING ? MHD_HTTP_ACCEPTED : MHD_HTTP_OK, j);
}

static enum MHD_Result get_events(struct MHD_Connection *c)
{
    EventClient *client = av_mallocz(sizeof(*client));
    if (!client)
        return MHD_NO;
    /* Starts with the drives as they are, so a client needs no other call */
    pthread_mutex_lock(&state.lock);
    json_t *init[MAX_DRIVES];
    int n = state.nb_drives;
    for (int i = 0; i < n; i++)
        init[i] = disc_event(state.drives[i]);
    pthread_mutex_unlock(&state.lock);

    client_append(client, "retry: 2000\n\n", 13);
    for (int i = 0; i < n; i++) {
        char *data = json_dumps(init[i], JSON_COMPACT | JSON_PRESERVE_ORDER);
        json_decref(init[i]);
        char *msg = av_asprintf("event: disc\ndata: %s\n\n", data ? data : "{}");
        free(data);
        if (msg)
            client_append(client, msg, strlen(msg));
        av_free(msg);
    }

    pthread_mutex_lock(&events.lock);
    client->next = events.clients;
    events.clients = client;
    pthread_mutex_unlock(&events.lock);

    struct MHD_Response *r = MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, 4096,
                                                               events_read, client, events_free);
    MHD_add_response_header(r, "Content-Type", "text/event-stream");
    MHD_add_response_header(r, "Cache-Control", "no-store");
    MHD_add_response_header(r, "X-Accel-Buffering", "no");
    enum MHD_Result ret = MHD_queue_response(c, MHD_HTTP_OK, r);
    MHD_destroy_response(r);
    return ret;
}

static enum MHD_Result route(struct MHD_Connection *c, const char *url, const char *method,
                             Request *req)
{
    char p[4][128];
    int n = split_path(url, p);
    if (n < 1)
        return send_error(c, MHD_HTTP_NOT_FOUND, "nothing at %s; the API is under " API, url);

    int get = !strcmp(method, "GET"), post = !strcmp(method, "POST");
    int del = !strcmp(method, "DELETE");

    if (!strcmp(p[0], "drives")) {
        if (n == 1)
            return get ? get_drives(c) : send_error(c, MHD_HTTP_METHOD_NOT_ALLOWED, "GET only");
        pthread_mutex_lock(&state.lock);
        Drive *d = find_drive(p[1]);
        json_t *dj = d && n == 2 ? drive_json(d) : NULL;
        pthread_mutex_unlock(&state.lock);
        if (!d)
            return send_error(c, MHD_HTTP_NOT_FOUND, "there is no drive \"%s\"", p[1]);
        if (n == 2)
            return get ? send_json(c, MHD_HTTP_OK, dj) :
                         (json_decref(dj), send_error(c, MHD_HTTP_METHOD_NOT_ALLOWED, "GET only"));
        if (n == 3 && !strcmp(p[2], "releases") && get)
            return get_releases(c, d);
        if (n == 3 && !strcmp(p[2], "fit") && get)
            return get_fit(c, d);
        if (n == 3 && !strcmp(p[2], "eject") && post)
            return post_eject(c, d);
        if (n == 3 && !strcmp(p[2], "offset") && post)
            return post_offset(c, d);
    } else if (!strcmp(p[0], "rips")) {
        if (n == 1 && get)
            return get_rips(c);
        if (n == 1 && post)
            return post_rip(c, req);
        if (n == 2) {
            char *end = NULL;
            long id = strtol(p[1], &end, 10);
            pthread_mutex_lock(&state.lock);
            Job *job = (end && !*end) ? find_job(id) : NULL;
            json_t *j = job && get ? job_json(job, 1) : NULL;
            pthread_mutex_unlock(&state.lock);
            if (!job)
                return send_error(c, MHD_HTTP_NOT_FOUND, "there is no rip %s", p[1]);
            if (get)
                return send_json(c, MHD_HTTP_OK, j);
            if (del)
                return delete_rip(c, job);
        }
    } else if (!strcmp(p[0], "events") && n == 1 && get) {
        return get_events(c);
    } else {
        return send_error(c, MHD_HTTP_NOT_FOUND, "nothing at %s", url);
    }
    return send_error(c, MHD_HTTP_METHOD_NOT_ALLOWED, "%s is not allowed on %s", method, url);
}

static enum MHD_Result handler(void *cls, struct MHD_Connection *c, const char *url,
                               const char *method, const char *version,
                               const char *upload_data, size_t *upload_data_size,
                               void **con_cls)
{
    Request *req = *con_cls;
    if (!req) {
        req = av_mallocz(sizeof(*req));
        if (!req)
            return MHD_NO;
        *con_cls = req;
        return MHD_YES;
    }
    if (*upload_data_size) {
        if (req->len + *upload_data_size > MAX_BODY) {
            req->too_large = 1;
        } else {
            char *b = av_realloc(req->body, req->len + *upload_data_size + 1);
            if (!b)
                return MHD_NO;
            req->body = b;
            memcpy(req->body + req->len, upload_data, *upload_data_size);
            req->len += *upload_data_size;
            req->body[req->len] = '\0';
        }
        *upload_data_size = 0;
        return MHD_YES;
    }

    if (!authorized(c))
        return unauthorized(c);
    return route(c, url, method, req);
}

static void request_done(void *cls, struct MHD_Connection *c, void **con_cls,
                         enum MHD_RequestTerminationCode toe)
{
    Request *req = *con_cls;
    if (req) {
        av_free(req->body);
        av_free(req);
        *con_cls = NULL;
    }
}

/* ------------------------------------------------------------------------ */

static void free_job(Job *job)
{
    av_free(job->release_id);
    av_free(job->folder);
    av_free(job->album);
    av_free(job->album_artist);
    av_free(job->fit_note);
    for (int i = 0; i < job->nb_tracks; i++)
        av_free(job->tracks[i].path);
    av_free(job->tracks);
    ad_strv_free(&job->errors, &job->nb_errors);
    av_free(job->error);
    av_free(job->out_folder);
    av_free(job->log_path);
    av_free(job->cue_path);
    av_free(job->cover_path);
    av_free(job);
}

int ad_daemon_run(ad_conf *conf)
{
    char err[512];
    state.conf = conf;

    if (ad_conf_token(conf, state.token, sizeof(state.token), err, sizeof(err)) < 0) {
        fprintf(stderr, "No API token: %s\n", err);
        return 1;
    }

    char pattern_err[256];
    if (ad_pattern_check(conf->pattern, pattern_err, sizeof(pattern_err)) < 0) {
        fprintf(stderr, "Invalid naming pattern: %s\n", pattern_err);
        return 1;
    }

    /* Signals go to the main thread alone, which waits for them */
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* Where to listen */
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                              .ai_flags = AI_PASSIVE | AI_NUMERICSERV };
    struct addrinfo *ai = NULL;
    char port[16];
    snprintf(port, sizeof(port), "%d", conf->port);
    int gai = getaddrinfo(conf->host, port, &hints, &ai);
    if (gai) {
        fprintf(stderr, "Cannot listen on %s:%d: %s\n", conf->host, conf->port, gai_strerror(gai));
        return 1;
    }

    unsigned flags = MHD_USE_THREAD_PER_CONNECTION | MHD_USE_INTERNAL_POLLING_THREAD |
                     MHD_USE_ERROR_LOG;
    if (ai->ai_family == AF_INET6)
        flags |= MHD_USE_IPv6;
    struct MHD_Daemon *mhd = MHD_start_daemon(flags, conf->port, NULL, NULL, handler, NULL,
                                              MHD_OPTION_SOCK_ADDR, ai->ai_addr,
                                              MHD_OPTION_NOTIFY_COMPLETED, request_done, NULL,
                                              MHD_OPTION_CONNECTION_TIMEOUT, (unsigned)0,
                                              MHD_OPTION_END);
    freeaddrinfo(ai);
    if (!mhd) {
        fprintf(stderr, "Cannot listen on %s:%d\n", conf->host, conf->port);
        return 1;
    }

    /* Drives: the configured ones, then udev's */
    for (int i = 0; i < conf->nb_drives; i++)
        add_drive(conf->drives[i], NULL);

    struct udev *udev = NULL;
    struct udev_monitor *mon = NULL;
    pthread_t udev_tid;
    int have_udev_thread = 0;
    if (conf->udev && (udev = udev_new())) {
        mon = udev_monitor_new_from_netlink(udev, "udev");
        if (mon) {
            udev_monitor_filter_add_match_subsystem_devtype(mon, "block", "disk");
            udev_monitor_enable_receiving(mon);
        }
        udev_enumerate_drives(udev);
        if (mon && pipe2(udev_pipe, O_CLOEXEC) == 0 &&
            !pthread_create(&udev_tid, NULL, udev_thread, mon))
            have_udev_thread = 1;
        else
            fprintf(stderr, "Not watching udev: media changes will not be noticed\n");
    }

    fprintf(stderr, "audiodump %s: listening on http://%s%s%s:%d" API ", %d drive%s\n",
            PROJECT_VERSION_STRING, strchr(conf->host, ':') ? "[" : "", conf->host,
            strchr(conf->host, ':') ? "]" : "", conf->port, state.nb_drives,
            state.nb_drives == 1 ? "" : "s");

    int sig;
    while (sigwait(&sigs, &sig) == 0 && sig == SIGHUP)
        ; /* Nothing to reload yet */
    fprintf(stderr, "Stopping\n");

    /* Stop everything that runs; what is queued stays undone */
    pthread_mutex_lock(&state.lock);
    atomic_store(&state.quit, 1);
    for (int i = 0; i < state.nb_jobs; i++) {
        if (state.jobs[i]->state == JOB_RUNNING)
            atomic_store(&state.jobs[i]->stop, 1);
        else if (state.jobs[i]->state == JOB_QUEUED)
            state.jobs[i]->state = JOB_STOPPED;
    }
    for (int i = 0; i < state.nb_drives; i++)
        pthread_cond_broadcast(&state.drives[i]->cond);
    pthread_mutex_unlock(&state.lock);

    pthread_mutex_lock(&events.lock);
    pthread_cond_broadcast(&events.cond);
    pthread_mutex_unlock(&events.lock);

    if (have_udev_thread) {
        if (write(udev_pipe[1], "q", 1) < 0) {}
        pthread_join(udev_tid, NULL);
    }
    for (int i = 0; i < state.nb_drives; i++)
        if (state.drives[i]->have_worker)
            pthread_join(state.drives[i]->worker, NULL);

    MHD_stop_daemon(mhd);

    if (mon)
        udev_monitor_unref(mon);
    if (udev)
        udev_unref(udev);
    if (udev_pipe[0] >= 0) {
        close(udev_pipe[0]);
        close(udev_pipe[1]);
    }

    for (int i = 0; i < state.nb_jobs; i++)
        free_job(state.jobs[i]);
    av_freep(&state.jobs);
    for (int i = 0; i < state.nb_drives; i++) {
        Drive *d = state.drives[i];
        disc_unref(&d->disc);
        av_free(d->queue);
        av_free(d->id);
        av_free(d->dev);
        av_free(d->model);
        av_free(d->syspath);
        pthread_cond_destroy(&d->cond);
        av_free(d);
    }
    return 0;
}
