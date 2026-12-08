/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's coverart.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later: the front cover from
 * the Cover Art Archive, embedded and saved beside the files.
 */

#pragma once

#include "audiodump.h"

/* Fetches the release's front cover into ctx->cover; no cover is no error */
int ad_cover_fetch(ad_ctx *ctx);

/* Writes the cover as fetched */
int ad_cover_save(ad_ctx *ctx, const char *path);

void ad_cover_free(ad_cover *c);
