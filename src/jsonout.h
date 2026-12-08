/*
 * This file is part of audiodump.
 *
 * What the API and the command line answer with, as JSON.
 */

#pragma once

#include <jansson.h>

#include "disc.h"
#include "release.h"

json_t *ad_json_disc(const ad_disc_info *info);
json_t *ad_json_release(const ad_release *r);
json_t *ad_json_fit_one(const ad_fit *f);

/* {"release": ..., "media": [fits, best first]} */
json_t *ad_json_fit(const ad_release *r, const ad_disc_info *info);

/* The releases holding the disc's disc ID, each with the medium that is the disc */
json_t *ad_json_releases_for_disc(const ad_disc_info *info, char *err, size_t err_len);

/* null for NULL */
json_t *ad_json_str(const char *s);
