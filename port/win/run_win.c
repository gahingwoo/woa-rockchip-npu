/*
 * run_win.c - charsiu's tools/charsiu_run.c, for paths with \ between the names
 *
 * It looks for the picture half of a model (mmproj-MODEL.gguf) in the
 * model's folder, and on Windows did not find that folder.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include "seps.h"
#include "../../external/charsiu/tools/charsiu_run.c"
