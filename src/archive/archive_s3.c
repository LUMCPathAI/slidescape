/*
  Slidescape, a whole-slide image viewer for digital pathology.
  Copyright (C) 2019-2026 Pieter Valkema
  SPDX-License-Identifier: GPL-3.0-or-later
*/
#include "archive_s3.h"
#include "remote.h"
#include "remote_url.h"
#include "platform_mutex.h"
#include "tls_platform.h"
#include <mbedtls/platform_util.h>
#include <inttypes.h>
#include <time.h>

static remote_url_t endpoint;
static const char* region;
static const char* access_key;
static const char* secret_key;
static bool use_tls;

/* One endpoint per archive process. Borrow exclusively, including across reads of
   different objects. No lock is held during the handshake or the range request. */
static platform_mutex_t pool_mutex = PLATFORM_MUTEX_INITIALIZER;
static tls_connection_t* idle[16];
static size_t idle_count;

typedef struct archive_s3_blob_t {
	u64 size;
	char path[];
} archive_s3_blob_t;

bool archive_s3_configure(const char* base) {
	region = getenv("AWS_REGION");
	access_key = getenv("AWS_ACCESS_KEY_ID");
	secret_key = getenv("AWS_SECRET_ACCESS_KEY");
	if (!remote_url_parse(&endpoint, base) || strpbrk(base, "?#\\") ||
	    !region || !*region || strlen(region) > 64 ||
	    strspn(region, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(region) ||
	    !access_key || !*access_key || strlen(access_key) > 128 ||
	    strspn(access_key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != strlen(access_key) ||
	    !secret_key || !*secret_key || strlen(secret_key) > 256) {
		return false;
	}
	use_tls = remote_url_protocol_equals(endpoint.protocol, "https");
	if (!use_tls && strcmp(endpoint.site, "127.0.0.1") != 0) {
		return false;
	}
	/* The endpoint path is supplied in URL-encoded form. Archive keys themselves
	   contain only unreserved characters and slashes. Preserve path segments. */
	const char* unreserved = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/";
	for (const char* p = endpoint.path; *p; ++p) {
		if (*p == '%' && p[1] && p[2] && strchr("0123456789ABCDEF", p[1]) && strchr("0123456789ABCDEF", p[2])) {
			p += 2;
		} else if (!strchr(unreserved, *p)) {
			return false;
		}
	}
	size_t length = strlen(endpoint.path);
	if (length && endpoint.path[length - 1] == '/') {
		endpoint.path[length - 1] = 0;
	}
	return slidescape_crypto_init() == PSA_SUCCESS;
}

static bool hmac_sha256(const u8* key, size_t key_size, const char* message, u8 digest[32]) {
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_algorithm_t algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attributes, algorithm);
	mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
	psa_status_t status = psa_import_key(&attributes, key, key_size, &id);
	psa_reset_key_attributes(&attributes);
	if (status != PSA_SUCCESS) {
		return false;
	}
	size_t written = 0;
	status = psa_mac_compute(id, algorithm, (const u8*)message, strlen(message), digest, 32, &written);
	psa_destroy_key(id);
	return status == PSA_SUCCESS && written == 32;
}

static void hex_digest(const u8 digest[32], char hex[65]) {
	const char digits[] = "0123456789abcdef";
	for (size_t i = 0; i < 32; ++i) {
		hex[i * 2] = digits[digest[i] >> 4];
		hex[i * 2 + 1] = digits[digest[i] & 15];
	}
	hex[64] = 0;
}

static bool signed_headers(const char* path, const char* range, char* headers, size_t capacity) {
	const char* empty_hash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
	const char* names = "host;range;x-amz-content-sha256;x-amz-date";
	mbedtls_time_t now = time(NULL);
	struct tm utc;
	char timestamp[17];
	if (!mbedtls_platform_gmtime_r(&now, &utc) ||
	    !strftime(timestamp, sizeof(timestamp), "%Y%m%dT%H%M%SZ", &utc)) {
		return false;
	}
	char date[9];
	snprintf(date, sizeof(date), "%.8s", timestamp);
	char canonical[3072];
	int length = snprintf(canonical, sizeof(canonical),
		"GET\n%s\n\nhost:%s\nrange:bytes=%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n\n%s\n%s",
		path, endpoint.host_header, range, empty_hash, timestamp, names, empty_hash);
	u8 digest[32];
	size_t written = 0;
	if (length < 0 || (size_t)length >= sizeof(canonical) ||
	    psa_hash_compute(PSA_ALG_SHA_256, (const u8*)canonical, length,
	                     digest, sizeof(digest), &written) != PSA_SUCCESS || written != 32) {
		return false;
	}
	char hex[65];
	hex_digest(digest, hex);
	char scope[96];
	snprintf(scope, sizeof(scope), "%s/%s/s3/aws4_request", date, region);
	char message[256];
	snprintf(message, sizeof(message), "AWS4-HMAC-SHA256\n%s\n%s\n%s", timestamp, scope, hex);
	char seed[261];
	size_t seed_size = (size_t)snprintf(seed, sizeof(seed), "AWS4%s", secret_key);
	bool ok = hmac_sha256((const u8*)seed, seed_size, date, digest) &&
		hmac_sha256(digest, sizeof(digest), region, digest) &&
		hmac_sha256(digest, sizeof(digest), "s3", digest) &&
		hmac_sha256(digest, sizeof(digest), "aws4_request", digest) &&
		hmac_sha256(digest, sizeof(digest), message, digest);
	mbedtls_platform_zeroize(seed, sizeof(seed));
	if (ok) {
		hex_digest(digest, hex);
		length = snprintf(headers, capacity,
			"Range: bytes=%s\r\nx-amz-date: %s\r\nx-amz-content-sha256: %s\r\n"
			"Authorization: AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s\r\n",
			range, timestamp, empty_hash, access_key, scope, names, hex);
		ok = length > 0 && (size_t)length < capacity;
	}
	mbedtls_platform_zeroize(digest, sizeof(digest));
	return ok;
}

struct archive_s3_request_t {
	tls_connection_t* connection;
	http_response_parser_t parser;
	i64 started;
	char request[4096];
	char expected_range[96];
	size_t written;
	size_t length;
	size_t size;
	void* dest;
	bool reused;
	bool connected;
	bool reusable;
};

int archive_s3_remaining_ms(const archive_s3_request_t* request) {
	int elapsed = (int)(get_seconds_elapsed(request->started, get_clock()) * 1000);
	return MAX(0, 10000 - elapsed);
}

bool archive_s3_expired(const archive_s3_request_t* request) {
	return archive_s3_remaining_ms(request) == 0;
}

int archive_s3_fd(const archive_s3_request_t* request) {
	return remote_stream_fd(request->connection);
}

void archive_s3_destroy(archive_s3_request_t* request) {
	if (!request) {
		return;
	}
	if (request->reusable) {
		platform_mutex_lock(&pool_mutex);
		if (idle_count < COUNT(idle)) {
			idle[idle_count++] = request->connection;
			request->connection = NULL;
		}
		platform_mutex_unlock(&pool_mutex);
	}
	remote_connection_close_and_free(request->connection);
	http_response_parser_destroy(&request->parser);
	free(request);
}

bool archive_s3_reconnect(archive_s3_request_t* request) {
	http_response_parser_destroy(&request->parser);
	remote_connection_close_and_free(request->connection);
	request->connection = remote_stream_prepare(endpoint.site, endpoint.port, use_tls);
	request->connected = false;
	request->reused = false;
	request->written = 0;
	return request->connection && http_response_parser_init_into(&request->parser, request->size, request->dest);
}

static source_read_result_t archive_s3_read(void* context, u64 offset, void* dest, size_t size);

archive_s3_request_t* archive_s3_prepare(const source_blob_t* blob, u64 offset, void* dest, size_t size) {
	if (blob->read != archive_s3_read || !size || offset > blob->size || size > blob->size - offset) {
		return NULL;
	}
	archive_s3_blob_t* object = blob->context;
	char range[64];
	snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, (uint64_t)offset, (uint64_t)(offset + size - 1));
	char headers[768];
	if (!signed_headers(object->path, range, headers, sizeof(headers))) {
		return NULL;
	}
	archive_s3_request_t* request = calloc(1, sizeof(*request));
	if (!request) {
		return NULL;
	}
	request->started = get_clock();
	request->dest = dest;
	request->size = size;
	snprintf(request->expected_range, sizeof(request->expected_range), "bytes %s/%" PRIu64, range, (uint64_t)object->size);
	int length = remote_build_http_request_headers(request->request, sizeof(request->request), REMOTE_HTTP_GET,
			endpoint.host_header, object->path, "*/*", NULL, 0, headers, false);
	if (length <= 0) {
		archive_s3_destroy(request);
		return NULL;
	}
	request->length = (size_t)length;
	platform_mutex_lock(&pool_mutex);
	if (idle_count) {
		request->connection = idle[--idle_count];
	}
	platform_mutex_unlock(&pool_mutex);
	request->reused = request->connection != NULL;
	request->connected = request->reused;
	bool ready = request->reused ? http_response_parser_init_into(&request->parser, size, dest)
	                             : archive_s3_reconnect(request);
	if (!ready) {
		archive_s3_destroy(request);
		return NULL;
	}
	return request;
}

archive_s3_status_t archive_s3_step(archive_s3_request_t* request) {
	if (archive_s3_expired(request)) {
		return ARCHIVE_S3_FAILED;
	}
	remote_io_status_t status = REMOTE_IO_READY;
	if (!request->connected) {
		status = remote_stream_connect(request->connection);
		request->connected = status == REMOTE_IO_READY;
	}
	/* Bound work per dispatch. TLS may already have plaintext buffered, so
	 * resume immediately at the slice boundary without waiting for another edge. */
	u8 buffer[KILOBYTES(16)];
	for (int i = 0; status == REMOTE_IO_READY && i < 16; ++i) {
		bool writing = request->written < request->length;
		size_t count = 0;
		if (writing) {
			status = remote_stream_io(request->connection, true, request->request + request->written,
					request->length - request->written, &count);
		} else {
			status = remote_stream_io(request->connection, false, buffer, sizeof(buffer), &count);
		}
		if (status != REMOTE_IO_READY) {
			break;
		}
		if (writing && count) {
			request->written += count;
			continue;
		}
		if (!count) {
			http_response_parser_finish(&request->parser);
			if (!request->parser.message_complete) {
				return request->reused ? ARCHIVE_S3_RECONNECT : ARCHIVE_S3_FAILED;
			}
		} else if (!http_response_parser_execute(&request->parser, buffer, count)) {
			return ARCHIVE_S3_FAILED;
		}
		if (request->parser.message_complete) {
			http_response_t* response = http_response_parser_take_response(&request->parser);
			bool ok = response && response->status_code == 206 && response->content_length == request->size &&
					response->content_range_count == 1 && strcmp(response->content_range, request->expected_range) == 0;
			request->reusable = ok && count && response->connection_reusable;
			if (response) {
				http_response_destroy(response);
			}
			return ok ? ARCHIVE_S3_DONE : ARCHIVE_S3_FAILED;
		}
	}
	switch (status) {
		case REMOTE_IO_READ: return ARCHIVE_S3_WAIT_READ;
		case REMOTE_IO_WRITE: return ARCHIVE_S3_WAIT_WRITE;
		case REMOTE_IO_RETRY:
		case REMOTE_IO_READY: return ARCHIVE_S3_AGAIN;
		default: return request->reused ? ARCHIVE_S3_RECONNECT : ARCHIVE_S3_FAILED;
	}
}

/* Generated representations and synchronous blob callers drive the same GET. */
static source_read_result_t archive_s3_read(void* context, u64 offset, void* dest, size_t size) {
	archive_s3_blob_t* object = context;
	source_blob_t blob = {object->size, object, archive_s3_read, NULL};
	archive_s3_request_t* request = archive_s3_prepare(&blob, offset, dest, size);
	if (!request) {
		return SOURCE_READ_IO_ERROR;
	}
	archive_s3_status_t status;
	do {
		status = archive_s3_step(request);
		if (status == ARCHIVE_S3_WAIT_READ || status == ARCHIVE_S3_WAIT_WRITE) {
			remote_io_status_t interest = status == ARCHIVE_S3_WAIT_READ ? REMOTE_IO_READ : REMOTE_IO_WRITE;
			int remaining = archive_s3_remaining_ms(request);
			if (!remaining || !remote_stream_wait(request->connection, interest, (u32)remaining)) {
				break;
			}
		} else if (status == ARCHIVE_S3_RECONNECT && !archive_s3_reconnect(request)) {
			break;
		}
	} while (status != ARCHIVE_S3_DONE && status != ARCHIVE_S3_FAILED);
	archive_s3_destroy(request);
	return status == ARCHIVE_S3_DONE ? SOURCE_READ_OK : SOURCE_READ_IO_ERROR;
}

void archive_s3_shutdown(void) {
	/* Called after the HTTP workers have drained. */
	while (idle_count) {
		remote_connection_close_and_free(idle[--idle_count]);
	}
}

bool archive_s3_open_object(source_blob_t* blob, const char* key, u64 size) {
	/* Object keys in the repository are URL-safe relative paths. Their layout
	   and the contents of the objects belong to the caller. */
	const char* safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/";
	if (!key || !*key || *key == '/' || strlen(key) > 1024 || strspn(key, safe) != strlen(key)) {
		return false;
	}
	size_t capacity = strlen(endpoint.path) + strlen(key) + 2;
	archive_s3_blob_t* object = malloc(sizeof(*object) + capacity);
	if (!object) {
		return false;
	}
	object->size = size;
	snprintf(object->path, capacity, "%s/%s", endpoint.path, key);
	*blob = (source_blob_t){size, object, archive_s3_read, free};
	return true;
}
