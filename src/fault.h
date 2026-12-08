/*
 * This file is part of audiodump.
 *
 * Faults on purpose: a source that wraps a drive or image and fails or
 * alters chosen frames, so the tests can see that the retry passes notice,
 * the log says so, and a stopped rip leaves no half file.
 *
 * The spec, given in AUDIODUMP_FAULTS, is a comma separated list of:
 *   fail@LSN[xN]  reading the frame at LSN fails, the first N times (default: always)
 *   flip@LSN[xN]  the frame at LSN comes back altered, differently each time,
 *                 the first N times (default: always)
 *   slow=MS       every read takes MS milliseconds longer
 */

#pragma once

#include <cdio/paranoia/cdda.h>

void ad_fault_install(cdrom_drive_t *drive, const char *spec);
void ad_fault_uninstall(cdrom_drive_t *drive);
