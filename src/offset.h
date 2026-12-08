/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip):
 * search_for_drive_offset and search_for_offset, Copyright (C) cyanrip's
 * authors, LGPL-2.1-or-later. As cyanrip's -f: finds the drive's read
 * offset with a disc AccurateRip knows.
 */

#pragma once

#include "audiodump.h"

typedef struct ad_offset_result {
    int found;
    int offset;       /* In samples */
    int confidence;   /* How many tracks agreed */
    char error[256];
} ad_offset_result;

int ad_offset_find(const char *dev_path, const ad_callbacks *cb, atomic_int *stop,
                   ad_offset_result *res);
