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

typedef struct archive_s3_request_t archive_s3_request_t;
typedef enum archive_s3_status_t {
	ARCHIVE_S3_DONE,
	ARCHIVE_S3_WAIT_READ,
	ARCHIVE_S3_WAIT_WRITE,
	ARCHIVE_S3_AGAIN,
	ARCHIVE_S3_RECONNECT,
	ARCHIVE_S3_FAILED
} archive_s3_status_t;
/* Prepare on a worker (DNS and trust store access). Step on socket readiness.
 * The blob and destination must remain valid until destroy. */
archive_s3_request_t* archive_s3_prepare(const source_blob_t* blob, u64 offset, void* dest, size_t size);
bool archive_s3_reconnect(archive_s3_request_t* request);
archive_s3_status_t archive_s3_step(archive_s3_request_t* request);
int archive_s3_fd(const archive_s3_request_t* request);
int archive_s3_remaining_ms(const archive_s3_request_t* request);
bool archive_s3_expired(const archive_s3_request_t* request);
void archive_s3_destroy(archive_s3_request_t* request);
