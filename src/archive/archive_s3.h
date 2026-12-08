/*
  Slidescape, a whole-slide image viewer for digital pathology.
  Copyright (C) 2019-2026 Pieter Valkema
  SPDX-License-Identifier: GPL-3.0-or-later
*/
#pragma once
#include "source_io.h"

/* Configure once before starting archive workers. The URL includes bucket/prefix. */
bool archive_s3_configure(const char* base);
void archive_s3_shutdown(void);
bool archive_s3_open_object(source_blob_t* blob, const char* key, u64 size);
