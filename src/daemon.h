/*
 * This file is part of audiodump.
 *
 * The daemon: drives watched with udev, rips as jobs with a queue per
 * drive, events for clients, and the HTTP API over them.
 */

#pragma once

#include "conf.h"

int ad_daemon_run(ad_conf *conf);
