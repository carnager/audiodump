/*
 * This file is part of audiodump. Ported from cyanrip's accurip.h,
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#pragma once

#include "audiodump.h"

int crip_get_accurip_ids(ad_ctx *ctx, uint32_t *id_type_1, uint32_t *id_type_2,
                         uint32_t *cddb_id);
int crip_fill_accurip(ad_ctx *ctx);
int crip_find_ar(ad_track *t, uint32_t checksum, int is_450);
