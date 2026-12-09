/*
 * This file is part of audiodump.
 *
 * The command line: rip a disc, look at it, find releases for it, find the
 * drive's offset, or serve the API.
 */

#include <getopt.h>
#include <signal.h>
#include <unistd.h>

#include <jansson.h>
#include <libavutil/log.h>

#include "audiodump.h"
#include "rip.h"
#include "disc.h"
#include "offset.h"
#include "release.h"
#include "naming.h"
#include "http.h"
#include "config.h"
#include "conf.h"
#include "daemon.h"
#include "jsonout.h"

static atomic_int stop_flag = 0;

static void on_quit_signal(int signo)
{
    if (atomic_load(&stop_flag)) {
        static const char msg[] = "Force quitting\n";
        if (write(2, msg, sizeof(msg) - 1) < 0) {}
        _exit(1);
    }
    static const char msg[] = "\r\nTrying to quit\n";
    if (write(2, msg, sizeof(msg) - 1) < 0) {}
    atomic_store(&stop_flag, 1);
}

static void usage(FILE *f)
{
    fprintf(f,
"audiodump %s, rips audio CDs accurately\n"
"\n"
"Usage:\n"
"  audiodump rip [options] <folder>   rip the disc into folder, by the naming pattern\n"
"  audiodump info [--device D]        the disc's TOC and IDs, as JSON\n"
"  audiodump releases [--device D]    the releases holding the disc's disc ID, as JSON\n"
"  audiodump fit --release MBID [--device D]\n"
"                                     how the release's media fit the disc, as JSON\n"
"  audiodump offset [--device D]      find the drive's read offset (as cyanrip -f)\n"
"  audiodump serve [--config FILE]    answer over the HTTP API\n"
"  audiodump token [--config FILE]    print the API token (made if there is none yet)\n"
"\n"
"Rip options:\n"
"  -d, --device D       the drive, or a disc image (.cue, .bin, .nrg, .toc); default /dev/sr0\n"
"  -s, --offset N       the drive's read offset in samples (required for drives)\n"
"  -R, --release MBID   tag with this MusicBrainz release, any release, a digital one too\n"
"  -c, --medium N       the release's medium the disc is (default: the one that fits best)\n"
"  -r, --retries N      retries per frame (default 10)\n"
"  -Z, --repeat N       rip each track until its checksum repeats N times\n"
"  -p, --pregap N=A     what to do with track N's pregap: default, drop, merge, track\n"
"  -P, --paranoia L     paranoia level 0..%d, none or max (default max)\n"
"  -S, --speed N        drive speed\n"
"  -n, --pattern P      naming pattern (default \"%s\")\n"
"  -A, --no-accurip     don't ask AccurateRip\n"
"  -C, --no-cover       don't fetch the cover\n"
"  -K, --no-replaygain  don't measure ReplayGain\n"
"  -X, --no-data        don't rip data tracks\n"
"  -O, --overread       read into the lead-in and lead-out\n"
"  -W, --no-deemphasis  keep preemphasized audio as it is\n"
"  -E, --deemphasis     deemphasize even when no track says it is preemphasized\n"
"  -q, --quiet          print only errors\n"
"\n", PROJECT_VERSION_STRING, crip_max_paranoia_level, AD_DEFAULT_PATTERN);
}

static const struct option rip_opts[] = {
    { "device",         required_argument, NULL, 'd' },
    { "offset",         required_argument, NULL, 's' },
    { "release",        required_argument, NULL, 'R' },
    { "medium",         required_argument, NULL, 'c' },
    { "retries",        required_argument, NULL, 'r' },
    { "repeat",         required_argument, NULL, 'Z' },
    { "pregap",         required_argument, NULL, 'p' },
    { "paranoia",       required_argument, NULL, 'P' },
    { "speed",          required_argument, NULL, 'S' },
    { "pattern",        required_argument, NULL, 'n' },
    { "no-accurip",     no_argument,       NULL, 'A' },
    { "no-cover",       no_argument,       NULL, 'C' },
    { "no-replaygain",  no_argument,       NULL, 'K' },
    { "no-data",        no_argument,       NULL, 'X' },
    { "overread",       no_argument,       NULL, 'O' },
    { "no-deemphasis",  no_argument,       NULL, 'W' },
    { "deemphasis",     no_argument,       NULL, 'E' },
    { "overwrite",      no_argument,       NULL, 'o' },
    { "quiet",          no_argument,       NULL, 'q' },
    { "config",         required_argument, NULL, 'f' },
    { "help",           no_argument,       NULL, 'h' },
    { NULL },
};

static int quiet = 0;

static void cli_log(void *opaque, const char *text)
{
    if (quiet)
        return;
    fputs(text, stdout);
    fflush(stdout);
}

typedef struct CliProgress {
    int64_t last;
} CliProgress;

static void cli_event(void *opaque, ad_ctx *ctx, enum ad_event ev,
                      ad_track *t, const char *msg)
{
    CliProgress *p = opaque;
    if (ev == AD_EV_ERROR && quiet) {
        fprintf(stderr, "%s\n", msg);
        return;
    }
    if (ev != AD_EV_PROGRESS || quiet || !isatty(1))
        return;
    int64_t now = ad_time_us();
    if (now - p->last < 200000 && t->progress_done != t->progress_total)
        return;
    p->last = now;
    printf("\rRipping track %i%s, progress - %0.2f%%%s     ", t->number,
           t->pass > 1 ? " again" : "",
           100.0 * t->progress_done / FFMAX(t->progress_total, 1),
           t->errors ? ", with errors" : "");
    if (t->progress_done == t->progress_total)
        printf("\n");
    fflush(stdout);
}

static int parse_paranoia(const char *s)
{
    if (!strcmp(s, "none"))
        return 0;
    if (!strcmp(s, "max"))
        return crip_max_paranoia_level;
    int l = atoi(s);
    if (l < 0 || l > crip_max_paranoia_level)
        return -1;
    return l;
}

static int parse_pregap(ad_settings *s, const char *arg)
{
    char *end = NULL;
    long n = strtol(arg, &end, 10);
    if (!end || *end != '=' || n < 0 || n > AD_MAX_TRACKS) {
        fprintf(stderr, "--pregap wants N=action, not \"%s\"\n", arg);
        return -1;
    }
    int a = ad_pregap_action_parse(end + 1);
    if (a < 0) {
        fprintf(stderr, "Unknown pregap action \"%s\"\n", end + 1);
        return -1;
    }
    /* Indexed by track number - 1, as cyanrip; track 0 has no pregap */
    if (n >= 1)
        s->pregap_action[n - 1] = a;
    return 0;
}

static void print_json(json_t *j)
{
    char *s = json_dumps(j, JSON_INDENT(2) | JSON_PRESERVE_ORDER);
    if (s) {
        puts(s);
        free(s);
    }
    json_decref(j);
}

static int cmd_rip(int argc, char **argv, ad_conf *conf)
{
    ad_rip_opts opts = { 0 };
    ad_settings_default(&opts.settings);
    const char *release_id = NULL;
    const char *device = NULL;
    int ret;

    opts.settings.max_retries = conf->retries;
    opts.settings.pattern = conf->pattern;

    int c;
    optind = 1;
    while ((c = getopt_long(argc, argv, "d:s:R:c:r:Z:p:P:S:n:ACKXOWEoqf:h", rip_opts, NULL)) != -1) {
        switch (c) {
        case 'd': device = optarg; break;
        case 's':
            opts.settings.offset = atoi(optarg);
            opts.settings.offset_set = 1;
            break;
        case 'R': release_id = optarg; break;
        case 'c': opts.medium = atoi(optarg); break;
        case 'r': opts.settings.max_retries = atoi(optarg); break;
        case 'Z': opts.settings.ripping_retries = atoi(optarg); break;
        case 'p':
            if (parse_pregap(&opts.settings, optarg) < 0)
                return 2;
            break;
        case 'P':
            if ((opts.settings.paranoia_level = parse_paranoia(optarg)) < 0) {
                fprintf(stderr, "Invalid paranoia level \"%s\"\n", optarg);
                return 2;
            }
            break;
        case 'S': opts.settings.speed = atoi(optarg); break;
        case 'n': opts.settings.pattern = optarg; break;
        case 'A': opts.settings.disable_accurip = 1; break;
        case 'C': opts.settings.disable_coverart = 1; break;
        case 'K': opts.settings.enable_replaygain = 0; break;
        case 'X': opts.settings.disable_data_tracks = 1; break;
        case 'O': opts.settings.overread_leadinout = 1; break;
        case 'W': opts.settings.deemphasis = 0; break;
        case 'E': opts.settings.force_deemphasis = 1; break;
        case 'o': opts.settings.allow_overwrite = 1; break;
        case 'q': quiet = 1; break;
        case 'f': break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }

    if (optind != argc - 1) {
        fprintf(stderr, "audiodump rip wants the folder to rip into\n");
        return 2;
    }
    opts.settings.folder = argv[optind];
    opts.settings.dev_path = (char *)(device ? device : conf->device);

    /* The offset kept for the drive's model, unless given */
    if (!opts.settings.offset_set && !ad_dev_is_image(opts.settings.dev_path)) {
        int off;
        if (ad_conf_drive_offset(conf, opts.settings.dev_path, &off) == 0) {
            opts.settings.offset = off;
            opts.settings.offset_set = 1;
        }
    }

    char perr[256];
    if (ad_pattern_check(opts.settings.pattern, perr, sizeof(perr)) < 0) {
        fprintf(stderr, "Invalid naming pattern: %s\n", perr);
        return 2;
    }

    ad_release *release = NULL;
    if (release_id) {
        char err[256];
        if (!quiet)
            printf("Looking up release %s on MusicBrainz...\n", release_id);
        if ((ret = ad_release_lookup(release_id, &release, err, sizeof(err))) < 0) {
            fprintf(stderr, "Release %s: %s\n", release_id, err);
            return 1;
        }
        opts.release = release;
    }

    signal(SIGINT, on_quit_signal);
    signal(SIGTERM, on_quit_signal);

    CliProgress prog = { 0 };
    ad_callbacks cb = { .opaque = &prog, .log = cli_log, .event = cli_event };
    enum ad_rip_result res = ad_rip_run(&opts, &cb, &stop_flag, NULL);

    ad_release_free(&release);

    switch (res) {
    case AD_RIP_OK:      return 0;
    case AD_RIP_STOPPED: return 3;
    default:             return 1;
    }
}

static const char *device_arg(int argc, char **argv, ad_conf *conf,
                              const char **release, int *medium)
{
    const char *dev = conf->device;
    static const struct option o[] = {
        { "device",  required_argument, NULL, 'd' },
        { "release", required_argument, NULL, 'R' },
        { "medium",  required_argument, NULL, 'c' },
        { "config",  required_argument, NULL, 'f' },
        { NULL },
    };
    int c;
    optind = 1;
    while ((c = getopt_long(argc, argv, "d:R:c:f:", o, NULL)) != -1) {
        if (c == 'd')
            dev = optarg;
        else if (c == 'R' && release)
            *release = optarg;
        else if (c == 'c' && medium)
            *medium = atoi(optarg);
        else if (c == '?')
            return NULL;
    }
    return dev;
}

static int cmd_info(int argc, char **argv, ad_conf *conf)
{
    const char *dev = device_arg(argc, argv, conf, NULL, NULL);
    if (!dev)
        return 2;
    ad_disc_info info;
    char err[256];
    if (ad_disc_info_read(dev, &info, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    print_json(ad_json_disc(&info));
    ad_disc_info_free(&info);
    return 0;
}

static int cmd_releases(int argc, char **argv, ad_conf *conf)
{
    const char *dev = device_arg(argc, argv, conf, NULL, NULL);
    if (!dev)
        return 2;
    ad_disc_info info;
    char err[256];
    if (ad_disc_info_read(dev, &info, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    json_t *j = ad_json_releases_for_disc(&info, err, sizeof(err));
    ad_disc_info_free(&info);
    if (!j) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    print_json(j);
    return 0;
}

static int cmd_fit(int argc, char **argv, ad_conf *conf)
{
    const char *release_id = NULL;
    const char *dev = device_arg(argc, argv, conf, &release_id, NULL);
    if (!dev)
        return 2;
    if (!release_id) {
        fprintf(stderr, "audiodump fit wants --release MBID\n");
        return 2;
    }
    ad_disc_info info;
    char err[256];
    if (ad_disc_info_read(dev, &info, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    ad_release *r = NULL;
    if (ad_release_lookup(release_id, &r, err, sizeof(err)) < 0) {
        fprintf(stderr, "Release %s: %s\n", release_id, err);
        ad_disc_info_free(&info);
        return 1;
    }
    print_json(ad_json_fit(r, &info));
    ad_release_free(&r);
    ad_disc_info_free(&info);
    return 0;
}

static int cmd_offset(int argc, char **argv, ad_conf *conf)
{
    const char *dev = device_arg(argc, argv, conf, NULL, NULL);
    if (!dev)
        return 2;

    signal(SIGINT, on_quit_signal);
    CliProgress prog = { 0 };
    ad_callbacks cb = { .opaque = &prog, .log = cli_log };
    ad_offset_result res;
    ad_offset_find(dev, &cb, &stop_flag, &res);
    if (!res.found) {
        fprintf(stderr, "No offset found: %s\n", res.error);
        return 1;
    }

    char model[128];
    if (!ad_dev_is_image(dev) && ad_drive_model(dev, model, sizeof(model)) == 0) {
        if (ad_conf_store_offset(conf, model, res.offset) == 0)
            printf("Kept %+d as the offset of every %s\n", res.offset, model);
    }
    return 0;
}

int main(int argc, char **argv)
{
    av_log_set_level(AV_LOG_QUIET);

    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help") ||
        !strcmp(argv[1], "help")) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    if (!strcmp(argv[1], "-V") || !strcmp(argv[1], "--version")) {
        printf("audiodump %s\n", PROJECT_VERSION_STRING);
        return 0;
    }

    /* --config may come anywhere */
    const char *conf_path = NULL;
    for (int i = 2; i < argc - 1; i++)
        if (!strcmp(argv[i], "--config") || !strcmp(argv[i], "-f"))
            conf_path = argv[i + 1];

    ad_conf conf;
    char err[512];
    if (ad_conf_load(&conf, conf_path, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        return 2;
    }
    ad_http_set_contact(conf.contact);

    const char *cmd = argv[1];
    int sub_argc = argc - 1;
    char **sub_argv = argv + 1;
    int ret;

    if (!strcmp(cmd, "rip"))
        ret = cmd_rip(sub_argc, sub_argv, &conf);
    else if (!strcmp(cmd, "info"))
        ret = cmd_info(sub_argc, sub_argv, &conf);
    else if (!strcmp(cmd, "releases"))
        ret = cmd_releases(sub_argc, sub_argv, &conf);
    else if (!strcmp(cmd, "fit"))
        ret = cmd_fit(sub_argc, sub_argv, &conf);
    else if (!strcmp(cmd, "offset"))
        ret = cmd_offset(sub_argc, sub_argv, &conf);
    else if (!strcmp(cmd, "serve"))
        ret = ad_daemon_run(&conf);
    else if (!strcmp(cmd, "token")) {
        char token[128];
        if (ad_conf_token(&conf, token, sizeof(token), err, sizeof(err)) < 0) {
            fprintf(stderr, "No API token: %s\n", err);
            ret = 1;
        } else {
            printf("%s\n", token);
            ret = 0;
        }
    }
    else {
        fprintf(stderr, "Unknown command \"%s\"\n\n", cmd);
        usage(stderr);
        ret = 2;
    }

    ad_conf_free(&conf);
    return ret;
}
