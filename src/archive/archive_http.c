/*
  Slidescape, a whole-slide image viewer for digital pathology.
  Copyright (C) 2019-2026  Pieter Valkema

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

// NOTE: we need to guarantee Winsock 2 is included 
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "archive_http.h"
#include "archive_s3.h"
#include "intrinsics.h"
#include "dicomweb.h"

#include "common.h"
#include "archive_index.h"
#include "archive_instance_provider.h"
#include "archive_representation.h"
#include "archive_routes.h"
#include "memrw.h"
#include "platform.h"
#include "work_queue.h"
#include "timerutils.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
typedef SOCKET archive_socket_t;
#define ARCHIVE_INVALID_SOCKET INVALID_SOCKET
#define archive_socket_close closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int archive_socket_t;
#define ARCHIVE_INVALID_SOCKET (-1)
#define archive_socket_close close
#endif

#define ARCHIVE_REQUEST_HEADER_LIMIT (16 * 1024)
#define ARCHIVE_MAX_FRAMES_PER_REQUEST 64
#define ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE MEGABYTES(256)

#define ARCHIVE_REQUEST_DEADLINE_MS 30000
#define ARCHIVE_SOCKET_IDLE_TIMEOUT_MS 5000
#define ARCHIVE_MAX_REQUESTS_PER_CONNECTION 256
#define ARCHIVE_RESPONSE_MEMORY_BUDGET MEGABYTES(512)

#define ARCHIVE_MAX_CONNECTIONS 128
#define ARCHIVE_WRITE_SLICE KILOBYTES(256)

typedef struct archive_output_t {
	struct archive_output_t* next;
	const u8* data;
	size_t size;
	void* allocation;
} archive_output_t;

typedef struct archive_frame_job_t {
	archive_route_match_t route;
	const archive_repository_t* repository;
	const archive_instance_record_t* record;
	archive_frame_representation_t selected;
	u32 numbers[ARCHIVE_MAX_FRAMES_PER_REQUEST];
	archive_instance_frame_t frames[ARCHIVE_MAX_FRAMES_PER_REQUEST];
	i32 count;
	i32 loaded;
	archive_frame_read_t* pending;
	archive_s3_status_t status;
} archive_frame_job_t;

typedef enum archive_phase_t {
	ARCHIVE_IDLE,
	ARCHIVE_HEADERS,
	ARCHIVE_WORKER,
	ARCHIVE_STORAGE,
	ARCHIVE_WRITING,
	ARCHIVE_CLOSED
} archive_phase_t;

typedef struct archive_connection_t {
	archive_socket_t socket;
	/* The worker owns all request state in ARCHIVE_WORKER and publishes its
	 * next phase with release ordering before waking the listener. */
	volatile i32 phase;
	i64 accepted_at;
	i64 last_progress;
	i32 request_count;
	bool keep_alive;
	bool input_waiting;
	bool send_failed;
	char* headers;
	size_t header_bytes;
	archive_output_t* first;
	archive_output_t* last;
	size_t output_offset;
	size_t reservation;
	archive_frame_job_t* job;
	const char* route_name;
	double queue_ms;
	double receive_ms;
	i64 queued_at;
	i64 output_ready;
} archive_connection_t;

typedef struct archive_client_task_t {
	archive_connection_t* connection;
	const archive_repository_t* repository;
	const archive_index_t* index;
} archive_client_task_t;

static bool archive_profile_requests;
static platform_mutex_t archive_response_budget_mutex = PLATFORM_MUTEX_INITIALIZER;
static size_t archive_response_bytes_reserved;
static archive_socket_t archive_wake_sender = ARCHIVE_INVALID_SOCKET;

static void archive_memrw_init_fixed(memrw_t* buffer, void* data, size_t capacity) {
	*buffer = (memrw_t){0};
	buffer->data = data;
	buffer->capacity = capacity;
	buffer->is_growing_disallowed = true;
}

static void archive_memrw_write_u64(memrw_t* buffer, u64 value) {
	char digits[32];
	size_t count = 0;
	do {
		digits[count++] = (char)('0' + value % 10);
		value /= 10;
	} while (value);
	while (count) memrw_write(digits + --count, buffer, 1);
}

static bool archive_socket_startup(void) {
#if defined(_WIN32)
	WSADATA data;
	return WSAStartup(MAKEWORD(2, 2), &data) == 0;
#else
	signal(SIGPIPE, SIG_IGN);
	return true;
#endif
}

static void archive_socket_shutdown(void) {
#if defined(_WIN32)
	WSACleanup();
#endif
}

static bool archive_nonblocking(archive_socket_t fd);

static archive_socket_t archive_create_loopback_listener(i32 family, u16 port) {
	archive_socket_t server = socket(family, SOCK_STREAM, IPPROTO_TCP);
	if (server == ARCHIVE_INVALID_SOCKET) return ARCHIVE_INVALID_SOCKET;
	int reuse = 1;
	setsockopt(server, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
	int result;
	if (family == AF_INET6) {
		/* Keep the listeners independent: this socket is for ::1 only. */
		int ipv6_only = 1;
		setsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY,
		           (const char*)&ipv6_only, sizeof(ipv6_only));
		struct sockaddr_in6 address = {0};
		address.sin6_family = AF_INET6;
		address.sin6_addr = in6addr_loopback;
		address.sin6_port = htons(port);
		result = bind(server, (struct sockaddr*)&address, sizeof(address));
	} else {
		struct sockaddr_in address = {0};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = htons(port);
		result = bind(server, (struct sockaddr*)&address, sizeof(address));
	}
	if (result != 0 || listen(server, 16) != 0 || !archive_nonblocking(server)) {
		archive_socket_close(server);
		return ARCHIVE_INVALID_SOCKET;
	}
	return server;
}

/* Each segment either owns its payload or borrows a frame pinned by the job.
 * The listener releases the entire response on completion or cancellation. */
static bool archive_append_output(archive_connection_t* connection, const void* data, size_t size, void* allocation) {
	archive_output_t* part = malloc(sizeof(*part));
	if (!part) {
		free(allocation);
		connection->send_failed = true;
		return false;
	}
	*part = (archive_output_t){.data = data, .size = size, .allocation = allocation};
	if (connection->last) {
		connection->last->next = part;
	} else {
		connection->first = part;
	}
	connection->last = part;
	return true;
}

static bool archive_copy_output(archive_connection_t* connection, const void* data, size_t size) {
	if (!size) {
		return true;
	}
	void* copy = malloc(size);
	if (!copy) {
		connection->send_failed = true;
		return false;
	}
	memcpy(copy, data, size);
	return archive_append_output(connection, copy, size, copy);
}

static void archive_release_response(archive_connection_t* connection) {
	while (connection->first) {
		archive_output_t* part = connection->first;
		connection->first = part->next;
		free(part->allocation);
		free(part);
	}
	connection->last = NULL;
	connection->output_offset = 0;
	if (connection->job) {
		archive_frame_job_t* job = connection->job;
		archive_frame_read_cancel(job->pending);
		for (i32 i = 0; i < job->loaded; ++i) {
			archive_instance_frame_destroy(job->frames + i);
		}
		free(job);
		connection->job = NULL;
	}
	if (connection->reservation) {
		platform_mutex_lock(&archive_response_budget_mutex);
		archive_response_bytes_reserved -= connection->reservation;
		platform_mutex_unlock(&archive_response_budget_mutex);
		connection->reservation = 0;
	}
}

static bool archive_send_headers(archive_connection_t* socket, i32 status, const char* reason,
		const char* content_type, size_t body_size) {
	char header[512];
	memrw_t builder;
	archive_memrw_init_fixed(&builder, header, sizeof(header));
	memrw_write_literal("HTTP/1.1 ", &builder);
	archive_memrw_write_u64(&builder, (u64)status);
	memrw_write_literal(" ", &builder);
	memrw_write_string(reason, &builder);
	memrw_write_literal("\r\nContent-Type: ", &builder);
	memrw_write_string(content_type, &builder);
	memrw_write_literal("\r\nContent-Length: ", &builder);
	archive_memrw_write_u64(&builder, (u64)body_size);
	memrw_write_literal("\r\nCache-Control: no-store\r\nConnection: ", &builder);
	if (socket->keep_alive) memrw_write_literal("keep-alive\r\n\r\n", &builder);
	else memrw_write_literal("close\r\n\r\n", &builder);
	return archive_copy_output(socket, header, builder.used_size);
}

static void archive_send_owned_body(archive_connection_t* client, const char* type, void* body, size_t size) {
	if (archive_send_headers(client, 200, "OK", type, size)) {
		archive_append_output(client, body, size, body);
	} else {
		free(body);
	}
}

static bool archive_send_json(archive_connection_t* socket, i32 status, const char* reason,
		const char* json) {
	size_t size = strlen(json);
	return archive_send_headers(socket, status, reason, "application/json", size) && archive_copy_output(socket, json, size);
}

static void archive_send_qido_response(archive_connection_t* client, const archive_index_t* index,
		const archive_route_match_t* route, const char* target) {
	size_t capacity = MEGABYTES(1);
	char* body = malloc(capacity);
	size_t body_size = 0;
	bool parsed = false;
	bool written = false;
	if (!body) {
		archive_send_json(client, 500, "Internal Server Error", "{\"error\":\"qido_response_failed\"}\n");
		return;
	}
	if (route->kind == ARCHIVE_ROUTE_QIDO_STUDIES) {
		archive_study_query_t query;
		parsed = archive_study_query_parse(target, &query);
		written = parsed && archive_index_write_studies_json(index, &query, body, capacity, &body_size);
	} else if (route->kind == ARCHIVE_ROUTE_QIDO_SERIES) {
		archive_series_query_t query;
		parsed = archive_series_query_parse(target, route->study_uid, &query);
		written = parsed && archive_index_write_series_json(index, &query, body, capacity, &body_size);
	} else if (route->kind == ARCHIVE_ROUTE_QIDO_INSTANCES) {
		archive_instance_query_t query;
		parsed = archive_instance_query_parse(target, route->study_uid, route->series_uid, &query);
		written = parsed && archive_index_write_instances_json(index, &query, body, capacity, &body_size);
	}
	if (!parsed) {
		archive_send_json(client, 400, "Bad Request", "{\"error\":\"invalid_qido_query\"}\n");
	} else if (!written) {
		archive_send_json(client, 500, "Internal Server Error", "{\"error\":\"qido_response_failed\"}\n");
	} else {
		archive_send_owned_body(client, "application/dicom+json", body, body_size);
		return;
	}
	free(body);
}

static char archive_ascii_lower(char value) {
	return value >= 'A' && value <= 'Z' ? (char)(value + ('a' - 'A')) : value;
}

static const char* archive_find_header(const char* headers, const char* name) {
	size_t name_length = strlen(name);
	for (const char* line = headers; line && *line; ) {
		const char* end = strstr(line, "\r\n");
		if (!end) break;
		if ((size_t)(end - line) > name_length && line[name_length] == ':') {
			size_t i = 0;
			while (i < name_length && archive_ascii_lower(line[i]) == archive_ascii_lower(name[i])) ++i;
			if (i == name_length) return line + name_length + 1;
		}
		line = end + 2;
	}
	return NULL;
}

static bool archive_header_has_token(const char* headers, const char* name, const char* token) {
	size_t name_size = strlen(name);
	size_t token_size = strlen(token);
	for (const char* line = headers; line && *line; ) {
		const char* end = strstr(line, "\r\n");
		if (!end) break;
		if ((size_t)(end - line) > name_size && line[name_size] == ':') {
			size_t i = 0;
			while (i < name_size && archive_ascii_lower(line[i]) == archive_ascii_lower(name[i])) ++i;
			if (i == name_size) {
				const char* value = line + name_size + 1;
				while (value < end) {
					while (value < end && (*value == ' ' || *value == '\t' || *value == ',')) ++value;
					const char* next = value;
					while (next < end && *next != ',') ++next;
					const char* last = next;
					while (last > value && (last[-1] == ' ' || last[-1] == '\t')) --last;
					if ((size_t)(last - value) == token_size) {
						i = 0;
						while (i < token_size && archive_ascii_lower(value[i]) == archive_ascii_lower(token[i])) ++i;
						if (i == token_size) return true;
					}
					value = next < end ? next + 1 : end;
				}
			}
		}
		line = end + 2;
	}
	return false;
}

/* The compact bootstrap is an explicit single-media-type opt-in. Ordinary
 * DICOMweb requests continue to receive the full standards representation. */
static bool archive_wants_compact_metadata(const char* headers) {
	const char* value = archive_find_header(headers, "Accept");
	if (!value) return false;
	while (*value == ' ' || *value == '\t') ++value;
	size_t length = strlen(DICOMWEB_COMPACT_METADATA_MEDIA_TYPE);
	if (strncasecmp(value, DICOMWEB_COMPACT_METADATA_MEDIA_TYPE, length) != 0) return false;
	value += length;
	while (*value == ' ' || *value == '\t') ++value;
	return value[0] == '\r' && value[1] == '\n';
}

static void archive_write_frame_part_header(memrw_t* builder, bool include_separator,
		const char* boundary, const archive_instance_frame_t* frame,
		const archive_route_match_t* route, u32 frame_number) {
	if (include_separator) memrw_write_literal("\r\n", builder);
	memrw_write_literal("--", builder);
	memrw_write_string(boundary, builder);
	memrw_write_literal("\r\nContent-Type: ", builder);
	memrw_write_string(frame->media_type, builder);
	memrw_write_literal("; transfer-syntax=", builder);
	memrw_write_string(frame->transfer_syntax_uid, builder);
	memrw_write_literal("\r\nContent-Location: /dicom-web/studies/", builder);
	memrw_write_string(route->study_uid, builder);
	memrw_write_literal("/series/", builder);
	memrw_write_string(route->series_uid, builder);
	memrw_write_literal("/instances/", builder);
	memrw_write_string(route->instance_uid, builder);
	memrw_write_literal("/frames/", builder);
	archive_memrw_write_u64(builder, frame_number);
	memrw_write_literal("\r\n\r\n", builder);
}

static void archive_send_wado_response_admitted(archive_connection_t* client,
		const archive_repository_t* repository, const archive_index_t* index,
		const archive_route_match_t* route, const char* request_headers) {
	char error[512] = {0};
	if (route->kind == ARCHIVE_ROUTE_WADO_SERIES_METADATA) {
		const archive_instance_record_t* records = NULL;
		i32 record_count = 0;
		if (!archive_index_find_series_instances(
				index, route->study_uid, route->series_uid,
				&records, &record_count)) {
			archive_send_json(client, 404, "Not Found",
			                  "{\"error\":\"series_not_found\"}\n");
			return;
		}
		char* json = NULL;
		size_t json_size = 0;
		if (!archive_instance_provider_get_series_metadata(
				repository, records, record_count, &json, &json_size,
				error, sizeof(error))) {
			fprintf(stderr, "archive metadata retrieval failed: %s\n", error);
			archive_send_json(client, 409, "Conflict",
			                  "{\"error\":\"representation_unavailable\"}\n");
			return;
		}
		archive_send_owned_body(client, "application/dicom+json", json, json_size);
		return;
	}
	const archive_instance_record_t* record = archive_index_find_instance(index,
		route->study_uid, route->series_uid, route->instance_uid);
	if (!record) {
		archive_send_json(client, 404, "Not Found", "{\"error\":\"instance_not_found\"}\n");
		return;
	}
	if (route->kind == ARCHIVE_ROUTE_WADO_INSTANCE_METADATA) {
		if (archive_wants_compact_metadata(request_headers)) {
			char* compact = NULL;
			size_t compact_size = 0;
			if (archive_instance_provider_get_compact_metadata(repository, record,
					&compact, &compact_size, error, sizeof(error))) {
				archive_send_owned_body(client, DICOMWEB_COMPACT_METADATA_MEDIA_TYPE, compact, compact_size);
				return;
			} else {
				archive_send_json(client, 406, "Not Acceptable", "{\"error\":\"compact_metadata_unavailable\"}\n");
			}
			free(compact);
			return;
		}
		char* json = NULL;
		size_t json_size = 0;
		if (!archive_instance_provider_get_metadata(repository, record, &json, &json_size,
				error, sizeof(error))) {
			fprintf(stderr, "archive metadata retrieval failed: %s\n", error);
			archive_send_json(client, 409, "Conflict", "{\"error\":\"representation_unavailable\"}\n");
			return;
		}
		archive_send_owned_body(client, "application/dicom+json", json, json_size);
		return;
	}

	u32 frame_numbers[ARCHIVE_MAX_FRAMES_PER_REQUEST];
	i32 frame_count = 0;
	if (!archive_frame_list_parse(route->frames, frame_numbers, COUNT(frame_numbers), &frame_count)) {
		archive_send_json(client, 400, "Bad Request", "{\"error\":\"invalid_or_excessive_frame_list\"}\n");
		return;
	}

	const char* accept = archive_find_header(request_headers, "Accept");
	const char* accept_end = accept ? strstr(accept, "\r\n") : NULL;
	size_t accept_size = accept && accept_end ? (size_t)(accept_end - accept) : 0;
	if (!accept_size) {
		archive_send_json(client, 406, "Not Acceptable",
		                  "{\"error\":\"accept_header_required\"}\n");
		return;
	}
	archive_frame_representation_t available[ARCHIVE_MAX_FRAME_REPRESENTATIONS] = {0};
	i32 available_count = archive_instance_provider_get_frame_representations(
		repository, record, available, COUNT(available), error, sizeof(error));
	if (available_count <= 0) {
		fprintf(stderr, "archive representation lookup failed: %s\n", error);
		archive_send_json(client, 409, "Conflict",
		                  "{\"error\":\"representation_unavailable\"}\n");
		return;
	}
	archive_frame_representation_t selected = {0};
	archive_representation_selection_result_t selection =
		archive_select_frame_representation(accept, accept_size, available,
		                                    available_count, &selected);
	if (selection != ARCHIVE_REPRESENTATION_SELECTED) {
		archive_send_json(client, 406, "Not Acceptable",
		                  "{\"error\":\"representation_not_acceptable\"}\n");
		return;
	}

	size_t frame_bytes = 0;
	if (!archive_instance_provider_get_frame_buffer_size(repository, record, frame_numbers,
			frame_count, &selected, &frame_bytes)) {
		archive_send_json(client, 409, "Conflict", "{\"error\":\"frame_unavailable\"}\n");
		return;
	}
	/* Reserve actual shell-derived bounds, not 256 MiB for a few KiB of JPEG.
	 * The old fixed reservation effectively limited the server to two requests. */
	size_t overhead = (size_t)frame_count * 768 + 64;
	if (frame_bytes > ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE - overhead) {
		archive_send_json(client, 413, "Content Too Large", "{\"error\":\"frame_response_too_large\"}\n");
		return;
	}
	platform_mutex_lock(&archive_response_budget_mutex);
	bool admitted = frame_bytes + overhead <= ARCHIVE_RESPONSE_MEMORY_BUDGET - archive_response_bytes_reserved;
	if (admitted) {
		client->reservation = frame_bytes + overhead;
		archive_response_bytes_reserved += client->reservation;
	}
	platform_mutex_unlock(&archive_response_budget_mutex);
	if (!admitted) {
		archive_send_json(client, 503, "Service Unavailable", "{\"error\":\"response_budget_busy\"}\n");
		return;
	}

	archive_frame_job_t* job = calloc(1, sizeof(*job));
	if (!job) {
		archive_send_json(client, 503, "Service Unavailable", "{\"error\":\"allocation_failed\"}\n");
		return;
	}
	client->job = job;
	job->route = *route;
	job->selected = selected;
	job->count = frame_count;
	job->record = record;
	job->repository = repository;
	memcpy(job->numbers, frame_numbers, frame_count * sizeof(*frame_numbers));
}

static bool archive_continue_frames(archive_connection_t* client) {
	archive_frame_job_t* job = client->job;
	archive_instance_frame_t* frames = job->frames;
	i32 frame_count = job->count;
	char error[256];
	while (job->loaded < frame_count) {
		i32 run = 0;
		if (get_seconds_elapsed(client->accepted_at, get_clock()) * 1000 >= ARCHIVE_REQUEST_DEADLINE_MS) {
			return false;
		}
		if (job->pending) {
			if (job->status == ARCHIVE_S3_RECONNECT) {
				if (archive_s3_reconnect(archive_frame_read_request(job->pending))) {
					job->status = ARCHIVE_S3_AGAIN;
					return true;
				}
			} else if (job->status == ARCHIVE_S3_DONE) {
				run = archive_frame_read_finish(job->pending, frames + job->loaded);
				job->pending = NULL;
			}
		} else {
			run = archive_instance_provider_get_frame_run(job->repository, job->record, job->numbers + job->loaded,
					frame_count - job->loaded, &job->selected, frames + job->loaded, &job->pending, error, sizeof(error));
			if (job->pending) {
				job->status = ARCHIVE_S3_AGAIN;
				return true;
			}
		}
		if (!run) {
			archive_send_json(client, 409, "Conflict", "{\"error\":\"frame_unavailable\"}\n");
			return false;
		}
		job->loaded += run;
	}
	static const char boundary[] = "slidescape-frame-boundary";
	size_t body_size = 0;
	for (i32 i = 0; i < frame_count; ++i) {
		char part_header[768];
		memrw_t builder;
		archive_memrw_init_fixed(&builder, part_header, sizeof(part_header));
		archive_write_frame_part_header(&builder, i != 0, boundary, frames + i, &job->route, job->numbers[i]);
		if (frames[i].size > ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE - body_size ||
		    builder.used_size > ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE - body_size - frames[i].size) {
			archive_send_json(client, 413, "Content Too Large", "{\"error\":\"frame_response_too_large\"}\n");
			return false;
		}
		body_size += builder.used_size + frames[i].size;
	}
	char closing[64];
	memrw_t closing_builder;
	archive_memrw_init_fixed(&closing_builder, closing, sizeof(closing));
	memrw_write_literal("\r\n--", &closing_builder);
	memrw_write_string(boundary, &closing_builder);
	memrw_write_literal("--\r\n", &closing_builder);
	size_t closing_size = closing_builder.used_size;
	if (closing_size > ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE - body_size) {
		archive_send_json(client, 500, "Internal Server Error", "{\"error\":\"frame_response_failed\"}\n");
		return false;
	}
	body_size += closing_size;
	char content_type[160];
	memrw_t content_type_builder;
	archive_memrw_init_fixed(&content_type_builder, content_type, sizeof(content_type));
	memrw_write_literal("multipart/related; type=\"", &content_type_builder);
	memrw_write_string(frames[0].media_type, &content_type_builder);
	memrw_write_literal("\"; transfer-syntax=", &content_type_builder);
	memrw_write_string(frames[0].transfer_syntax_uid, &content_type_builder);
	memrw_write_literal("; boundary=", &content_type_builder);
	memrw_write_string(boundary, &content_type_builder);
	memrw_putc('\0', &content_type_builder);
	/* Fetch and validate all frames before committing the response headers, then
	 * send them directly. There is no second allocation/copy of the whole body. */
	bool sent = archive_send_headers(client, 200, "OK", content_type, body_size);
	for (i32 i = 0; i < frame_count; ++i) {
		char part_header[768];
		memrw_t part_header_builder;
		archive_memrw_init_fixed(&part_header_builder, part_header, sizeof(part_header));
		archive_write_frame_part_header(&part_header_builder, i != 0, boundary,
			frames + i, &job->route, job->numbers[i]);
		sent = sent && archive_copy_output(client, part_header, part_header_builder.used_size) &&
			archive_append_output(client, frames[i].data, frames[i].size, NULL);
	}
	if (sent) {
		archive_copy_output(client, closing, closing_size);
	}
	return false;
}

static void archive_send_wado_response(archive_connection_t* client,
		const archive_repository_t* repository, const archive_index_t* index,
		const archive_route_match_t* route, const char* request_headers) {
	size_t reservation = route->kind == ARCHIVE_ROUTE_WADO_FRAMES ? 0 : ARCHIVE_MAX_MULTIPART_RESPONSE_SIZE;
	if (route->kind == ARCHIVE_ROUTE_WADO_INSTANCE_METADATA && archive_wants_compact_metadata(request_headers))
		reservation = DICOMWEB_MAX_COMPACT_METADATA_SIZE;
	platform_mutex_lock(&archive_response_budget_mutex);
	bool admitted = reservation <= ARCHIVE_RESPONSE_MEMORY_BUDGET - archive_response_bytes_reserved;
	if (admitted) archive_response_bytes_reserved += reservation;
	platform_mutex_unlock(&archive_response_budget_mutex);
	if (!admitted) {
		archive_send_json(client, 503, "Service Unavailable", "{\"error\":\"response_budget_busy\"}\n");
		return;
	}
	client->reservation = reservation;
	archive_send_wado_response_admitted(client, repository, index, route, request_headers);
}

static void archive_handle_request_with_buffer(archive_connection_t* client,
		const archive_repository_t* repository, const archive_index_t* index,
		char* request) {
	char method_text[16] = {0};
	char target[2048] = {0};
	char version[16] = {0};
	char* request_line_end = strstr(request, "\r\n");
	if (!request_line_end) {
		archive_send_json(client, 400, "Bad Request", "{\"error\":\"invalid_request_line\"}\n");
		return;
	}
	*request_line_end = '\0';
	const char* request_headers = request_line_end + 2;
	i32 consumed = 0;
	if (sscanf(request, "%15s %2047s %15s%n", method_text, target, version, &consumed) != 3 ||
	    request[consumed] != '\0' || strcmp(version, "HTTP/1.1") != 0) {
		archive_send_json(client, 400, "Bad Request", "{\"error\":\"invalid_request_line\"}\n");
		return;
	}
	archive_http_method_t method = archive_http_method_parse(method_text);
	if (method == ARCHIVE_HTTP_METHOD_UNKNOWN) {
		archive_send_json(client, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}\n");
		return;
	}
	/* Request bodies are not consumed by this read-only server. Never reuse a
	 * connection if one could be waiting after the header block. */
	client->keep_alive = client->request_count < ARCHIVE_MAX_REQUESTS_PER_CONNECTION &&
	                     !archive_header_has_token(request_headers, "Connection", "close") &&
	                     !archive_find_header(request_headers, "Content-Length") &&
	                     !archive_find_header(request_headers, "Transfer-Encoding");
	archive_route_match_t route;
	if (!archive_route_match(method, target, &route)) {
		archive_send_json(client, 404, "Not Found", "{\"error\":\"route_not_found\"}\n");
		return;
	}
	client->route_name = archive_route_kind_string(route.kind);
	if (route.kind == ARCHIVE_ROUTE_HEALTH) {
		archive_instance_provider_cache_stats_t stats =
			archive_instance_provider_get_cache_stats();
		char body[1024];
		memrw_t builder;
		archive_memrw_init_fixed(&builder, body, sizeof(body));
		memrw_write_literal("{\"status\":\"ok\",\"service\":\"slidescape-pathology-archive\","
			"\"repositorySchemaVersion\":", &builder);
		archive_memrw_write_u64(&builder, ARCHIVE_REPOSITORY_SCHEMA_VERSION);
		platform_mutex_lock(&archive_response_budget_mutex);
		size_t reserved = archive_response_bytes_reserved;
		platform_mutex_unlock(&archive_response_budget_mutex);
		memrw_write_literal(",\"responseBytesReserved\":", &builder);
		archive_memrw_write_u64(&builder, reserved);
		memrw_write_literal(",\"part10Cache\":{\"resident\":", &builder);
		archive_memrw_write_u64(&builder, (u64)stats.resident_count);
		memrw_write_literal(",\"capacity\":", &builder);
		archive_memrw_write_u64(&builder, (u64)stats.capacity);
		memrw_write_literal(",\"hits\":", &builder);
		archive_memrw_write_u64(&builder, stats.hits);
		memrw_write_literal(",\"misses\":", &builder);
		archive_memrw_write_u64(&builder, stats.misses);
		memrw_write_literal(",\"evictions\":", &builder);
		archive_memrw_write_u64(&builder, stats.evictions);
		memrw_write_literal(",\"payloadBytes\":", &builder);
		archive_memrw_write_u64(&builder, stats.payload_bytes);
		memrw_write_literal("},\"shellCache\":{\"resident\":", &builder);
		archive_memrw_write_u64(&builder, (u64)stats.shell_resident_count);
		memrw_write_literal(",\"capacity\":", &builder);
		archive_memrw_write_u64(&builder, (u64)stats.shell_capacity);
		memrw_write_literal(",\"hits\":", &builder);
		archive_memrw_write_u64(&builder, stats.shell_hits);
		memrw_write_literal(",\"misses\":", &builder);
		archive_memrw_write_u64(&builder, stats.shell_misses);
		memrw_write_literal(",\"evictions\":", &builder);
		archive_memrw_write_u64(&builder, stats.shell_evictions);
		memrw_write_literal(",\"bytes\":", &builder);
		archive_memrw_write_u64(&builder, stats.shell_bytes);
		memrw_write_literal("}}\n", &builder);
		memrw_putc('\0', &builder);
		archive_send_json(client, 200, "OK", body);
		return;
	}
	if (route.kind == ARCHIVE_ROUTE_QIDO_STUDIES || route.kind == ARCHIVE_ROUTE_QIDO_SERIES ||
	    route.kind == ARCHIVE_ROUTE_QIDO_INSTANCES) {
		archive_send_qido_response(client, index, &route, target);
		return;
	}
	if (route.kind == ARCHIVE_ROUTE_WADO_SERIES_METADATA ||
	    route.kind == ARCHIVE_ROUTE_WADO_INSTANCE_METADATA ||
	    route.kind == ARCHIVE_ROUTE_WADO_FRAMES) {
		archive_send_wado_response(client, repository, index, &route, request_headers);
		return;
	}
	char body[256];
	memrw_t builder;
	archive_memrw_init_fixed(&builder, body, sizeof(body));
	memrw_write_literal("{\"error\":\"not_implemented\",\"route\":\"", &builder);
	memrw_write_string(archive_route_kind_string(route.kind), &builder);
	memrw_write_literal("\"}\n", &builder);
	memrw_putc('\0', &builder);
	archive_send_json(client, 501, "Not Implemented", body);
}

static void archive_handle_client_task(i32 logical_thread_index, void* userdata) {
	(void)logical_thread_index;
	archive_client_task_t* task = userdata;
	archive_connection_t* client = task->connection;
	client->queue_ms += get_seconds_elapsed(client->queued_at, get_clock()) * 1000.0;
	temp_memory_t temp = begin_temp_memory_on_local_thread();
	if (!client->job) {
		archive_handle_request_with_buffer(client, task->repository, task->index, client->headers);
	}
	bool pending = client->job && archive_continue_frames(client);
	release_temp_memory(&temp);
	archive_phase_t next = ARCHIVE_CLOSED;
	if (pending) {
		next = ARCHIVE_STORAGE;
	} else if (client->first && !client->send_failed) {
		next = ARCHIVE_WRITING;
		client->output_ready = get_clock();
		client->last_progress = client->output_ready;
	}
	/* Publish last. The listener can immediately free or redispatch client. */
	atomic_store_release(&client->phase, next);
	send(archive_wake_sender, "w", 1, 0);
}

#if defined(_WIN32)
typedef WSAPOLLFD archive_poll_fd_t;
#define archive_poll WSAPoll
#else
typedef struct pollfd archive_poll_fd_t;
#define archive_poll poll
#endif

static bool archive_nonblocking(archive_socket_t fd) {
#if defined(_WIN32)
	u_long enabled = 1;
	return ioctlsocket(fd, FIONBIO, &enabled) == 0;
#else
	int flags = fcntl(fd, F_GETFL);
	return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static bool archive_socket_would_block(void) {
#if defined(_WIN32)
	int error = WSAGetLastError();
	return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
	return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

/* A datagram wakes poll across all supported platforms. If the receive
 * buffer fills, a previous notification is already waiting for the listener. */
static bool archive_open_wakeup(archive_socket_t* receiver) {
	*receiver = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	archive_wake_sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	struct sockaddr_in address = {0};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#if defined(_WIN32)
	int length = sizeof(address);
#else
	socklen_t length = sizeof(address);
#endif
	return *receiver != ARCHIVE_INVALID_SOCKET && archive_wake_sender != ARCHIVE_INVALID_SOCKET &&
			bind(*receiver, (struct sockaddr*)&address, sizeof(address)) == 0 &&
			getsockname(*receiver, (struct sockaddr*)&address, &length) == 0 &&
			connect(archive_wake_sender, (struct sockaddr*)&address, length) == 0 &&
			archive_nonblocking(*receiver) && archive_nonblocking(archive_wake_sender);
}

static void archive_dispatch(archive_connection_t* client, const archive_repository_t* repository,
		const archive_index_t* index) {
	client->queued_at = get_clock();
	archive_client_task_t task = {client, repository, index};
	atomic_store_release(&client->phase, ARCHIVE_WORKER);
	if (!thread_pool_submit_task(&global_thread_pool, archive_handle_client_task, &task, sizeof(task))) {
		client->keep_alive = false;
		archive_send_json(client, 503, "Service Unavailable", "{\"error\":\"server_busy\"}\n");
		client->output_ready = get_clock();
		client->last_progress = client->output_ready;
		atomic_store_release(&client->phase, client->send_failed ? ARCHIVE_CLOSED : ARCHIVE_WRITING);
	}
}

static void archive_receive_headers(archive_connection_t* client, const archive_repository_t* repository,
		const archive_index_t* index) {
	/* Peek only to find the terminator. Leave pipelined bytes in the socket. */
	size_t used = client->header_bytes;
	int available = (int)recv(client->socket, client->headers + used, ARCHIVE_REQUEST_HEADER_LIMIT - (int)used, MSG_PEEK);
	if (available <= 0) {
		if (!available || !archive_socket_would_block()) {
			client->phase = ARCHIVE_CLOSED;
		}
		return;
	}
	client->headers[used + available] = 0;
	char* end = strstr(client->headers + (used > 3 ? used - 3 : 0), "\r\n\r\n");
	int want = end ? (int)(end + 4 - client->headers - used) : available;
	int received = (int)recv(client->socket, client->headers + used, want, 0);
	if (received <= 0) {
		if (!received || !archive_socket_would_block()) {
			client->phase = ARCHIVE_CLOSED;
		}
		return;
	}
	client->header_bytes += received;
	client->headers[client->header_bytes] = 0;
	client->last_progress = get_clock();
	if (end && received == want) {
		client->receive_ms = get_seconds_elapsed(client->accepted_at, client->last_progress) * 1000.0;
		archive_dispatch(client, repository, index);
	} else if (client->header_bytes == ARCHIVE_REQUEST_HEADER_LIMIT) {
		archive_send_json(client, 400, "Bad Request", "{\"error\":\"invalid_request_headers\"}\n");
		client->output_ready = client->last_progress;
		client->phase = client->send_failed ? ARCHIVE_CLOSED : ARCHIVE_WRITING;
	}
}

static void archive_write_ready(archive_connection_t* client) {
	size_t budget = ARCHIVE_WRITE_SLICE;
	while (client->first && budget) {
		archive_output_t* part = client->first;
		size_t remaining = part->size - client->output_offset;
		if (remaining) {
			int sent = (int)send(client->socket, (const char*)part->data + client->output_offset,
					(int)MIN(remaining, budget), 0);
			if (sent <= 0) {
				if (!sent || !archive_socket_would_block()) {
					client->phase = ARCHIVE_CLOSED;
				}
				return;
			}
			client->last_progress = get_clock();
			client->output_offset += sent;
			budget -= sent;
		}
		if (client->output_offset == part->size) {
			client->first = part->next;
			client->output_offset = 0;
			free(part->allocation);
			free(part);
		}
	}
	if (!client->first) {
		i64 now = get_clock();
		if (archive_profile_requests) {
			double elapsed = get_seconds_elapsed(client->accepted_at, now) * 1000.0;
			double send_ms = get_seconds_elapsed(client->output_ready, now) * 1000.0;
			fprintf(stderr, "archive timing: route=%s queue=%.3f ms receive=%.3f ms work=%.3f ms send=%.3f ms total=%.3f ms\n",
					client->route_name, client->queue_ms, client->receive_ms,
					MAX(0.0, elapsed - send_ms - client->queue_ms - client->receive_ms), send_ms, elapsed);
		}
		archive_release_response(client);
		client->last_progress = now;
		client->phase = client->keep_alive ? ARCHIVE_IDLE : ARCHIVE_CLOSED;
	}
}

/* A reset on Darwin can report readability without POLLHUP. Peek once to
 * distinguish it from a pipelined request or a legitimate write-half-close.
 * Leave pipelined bytes untouched until the current response is complete. */
static bool archive_check_storage_client(archive_connection_t* client) {
	char byte;
	int result = (int)recv(client->socket, &byte, 1, MSG_PEEK);
	if (result < 0) {
		return archive_socket_would_block();
	}
	client->input_waiting = true;
	if (result == 0) {
		client->keep_alive = false;
	}
	return true;
}

static void archive_storage_ready(archive_connection_t* client, const archive_repository_t* repository,
		const archive_index_t* index) {
	archive_frame_job_t* job = client->job;
	job->status = archive_s3_step(archive_frame_read_request(job->pending));
	if (job->status == ARCHIVE_S3_DONE || job->status == ARCHIVE_S3_FAILED || job->status == ARCHIVE_S3_RECONNECT) {
		archive_dispatch(client, repository, index);
	}
}

static archive_connection_t* archive_accept_client(archive_socket_t listener) {
	archive_socket_t fd = accept(listener, NULL, NULL);
	if (fd == ARCHIVE_INVALID_SOCKET) {
		return NULL;
	}
	int no_delay = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&no_delay, sizeof(no_delay));
	archive_connection_t* client = calloc(1, sizeof(*client));
	if (client) {
		client->headers = malloc(ARCHIVE_REQUEST_HEADER_LIMIT + 1);
	}
	if (!client || !client->headers || !archive_nonblocking(fd)) {
		if (client) {
			free(client->headers);
		}
		free(client);
		archive_socket_close(fd);
		return NULL;
	}
	client->socket = fd;
	client->last_progress = get_clock();
	return client;
}

static void archive_close_client(archive_connection_t* client) {
	archive_release_response(client);
	archive_socket_close(client->socket);
	free(client->headers);
	free(client);
}

static bool archive_serve_connections(archive_socket_t listeners[2], archive_socket_t wake,
		const archive_repository_t* repository, const archive_index_t* index, size_t max_requests) {
	archive_connection_t* clients[ARCHIVE_MAX_CONNECTIONS] = {0};
	int count = 0;
	size_t handled = 0;
	for (;;) {
		archive_poll_fd_t fds[3 + 2 * ARCHIVE_MAX_CONNECTIONS];
		int client_fd[ARCHIVE_MAX_CONNECTIONS];
		int storage_fd[ARCHIVE_MAX_CONNECTIONS];
		int listener_fd[2] = {-1, -1};
		int nfds = 1;
		fds[0] = (archive_poll_fd_t){.fd = wake, .events = POLLIN};
		bool accepting = !max_requests || handled < max_requests;
		for (int i = 0; accepting && count < ARCHIVE_MAX_CONNECTIONS && i < 2; ++i) {
			if (listeners[i] != ARCHIVE_INVALID_SOCKET) {
				listener_fd[i] = nfds;
				fds[nfds++] = (archive_poll_fd_t){.fd = listeners[i], .events = POLLIN};
			}
		}
		int timeout = -1;
		i64 now = get_clock();
		for (int i = count - 1; i >= 0; --i) {
			archive_connection_t* client = clients[i];
			archive_phase_t phase = atomic_load_acquire(&client->phase);
			if (phase == ARCHIVE_WORKER) {
				client_fd[i] = -1;
				storage_fd[i] = -1;
				continue;
			}
			int left = ARCHIVE_REQUEST_DEADLINE_MS;
			if (phase != ARCHIVE_IDLE && phase != ARCHIVE_CLOSED) {
				left -= (int)(get_seconds_elapsed(client->accepted_at, now) * 1000);
			}
			if (phase != ARCHIVE_STORAGE) {
				int idle_left = ARCHIVE_SOCKET_IDLE_TIMEOUT_MS - (int)(get_seconds_elapsed(client->last_progress, now) * 1000);
				left = MIN(left, idle_left);
			}
			if (phase == ARCHIVE_CLOSED || left <= 0 || (!accepting && phase == ARCHIVE_IDLE)) {
				archive_close_client(client);
				--count;
				if (i < count) {
					clients[i] = clients[count];
					client_fd[i] = client_fd[count];
					storage_fd[i] = storage_fd[count];
				}
				timeout = 0;
				continue;
			}
			timeout = timeout < 0 ? left : MIN(timeout, left);
			/* While storage is pending retain a client poll entry for errors/hangup. */
			short events = phase == ARCHIVE_WRITING ? POLLOUT : POLLIN;
			client_fd[i] = nfds;
			fds[nfds++] = (archive_poll_fd_t){.fd = client->socket, .events = phase == ARCHIVE_STORAGE && client->input_waiting ? 0 : events};
			storage_fd[i] = -1;
			if (phase == ARCHIVE_STORAGE) {
				archive_s3_request_t* request = archive_frame_read_request(client->job->pending);
				if (client->job->status == ARCHIVE_S3_AGAIN || archive_s3_expired(request)) {
					timeout = 0;
				} else {
					storage_fd[i] = nfds;
					fds[nfds++] = (archive_poll_fd_t){.fd = archive_s3_fd(request),
							.events = client->job->status == ARCHIVE_S3_WAIT_WRITE ? POLLOUT : POLLIN};
					timeout = MIN(timeout, archive_s3_remaining_ms(request));
				}
			}
		}
		if (!count && !accepting) {
			return true;
		}
		int ready = archive_poll(fds, nfds, timeout);
		if (ready < 0) {
#if !defined(_WIN32)
			if (errno == EINTR) {
				continue;
			}
#endif
			break;
		}
		if (fds[0].revents) {
			char data[256];
			while (recv(wake, data, sizeof(data), 0) > 0) {
				/* Drain queued notifications before rebuilding interests. */
			}
		}
		for (int i = 0; i < count; ++i) {
			if (client_fd[i] < 0) {
				continue;
			}
			archive_connection_t* client = clients[i];
			short revents = fds[client_fd[i]].revents;
			if (revents & (POLLERR | POLLNVAL | POLLHUP)) {
				client->phase = ARCHIVE_CLOSED;
			} else if (client->phase == ARCHIVE_STORAGE) {
				if ((revents & POLLIN) && !archive_check_storage_client(client)) {
					client->phase = ARCHIVE_CLOSED;
					continue;
				}
				if (storage_fd[i] < 0 || fds[storage_fd[i]].revents ||
				    archive_s3_expired(archive_frame_read_request(client->job->pending))) {
					archive_storage_ready(client, repository, index);
				}
			} else if (client->phase == ARCHIVE_WRITING && (revents & POLLOUT)) {
				archive_write_ready(client);
			} else if (revents & POLLIN) {
				if (client->phase == ARCHIVE_IDLE) {
					if (max_requests && handled >= max_requests) {
						continue;
					}
					client->phase = ARCHIVE_HEADERS;
					client->accepted_at = get_clock();
					client->header_bytes = 0;
					client->input_waiting = false;
					client->queue_ms = 0;
					client->route_name = "invalid";
					client->keep_alive = false;
					++client->request_count;
					++handled;
				}
				archive_receive_headers(client, repository, index);
			}
		}
		for (int i = 0; count < ARCHIVE_MAX_CONNECTIONS && i < 2; ++i) {
			if (listener_fd[i] < 0 || !(fds[listener_fd[i]].revents & POLLIN)) {
				continue;
			}
			archive_connection_t* client = archive_accept_client(listeners[i]);
			if (client) {
				clients[count++] = client;
			}
		}
	}
	thread_pool_wait_for_completion(&global_thread_pool);
	for (int i = 0; i < count; ++i) {
		archive_close_client(clients[i]);
	}
	return false;
}

int archive_http_serve(const archive_repository_t* repository, u16 port,
		size_t max_requests, i32 worker_count) {
	if (!repository || !repository->root[0] || !archive_socket_startup()) return 1;
	const char* profile = getenv("SLIDESCAPE_ARCHIVE_PROFILE");
	archive_profile_requests = profile && strcmp(profile, "1") == 0;
	if (!archive_instance_provider_initialize(worker_count)) {
		fprintf(stderr, "Could not initialize archive instance providers\n");
		archive_socket_shutdown();
		return 1;
	}
	archive_index_t index = {0};
	char index_error[512] = {0};
	if (!archive_index_open(&index, repository, index_error, sizeof(index_error))) {
		fprintf(stderr, "Could not open published archive index: %s\n", index_error);
		archive_instance_provider_shutdown();
		archive_socket_shutdown();
		return 1;
	}
	archive_socket_t ipv4_server = archive_create_loopback_listener(AF_INET, port);
	if (ipv4_server == ARCHIVE_INVALID_SOCKET) {
		fprintf(stderr, "Could not bind archive to 127.0.0.1:%u\n", (unsigned)port);
		archive_index_destroy(&index);
		archive_instance_provider_shutdown();
		archive_socket_shutdown();
		return 1;
	}
	archive_socket_t ipv6_server = archive_create_loopback_listener(AF_INET6, port);
	if (ipv6_server == ARCHIVE_INVALID_SOCKET) {
		fprintf(stderr, "Warning: could not bind archive to [::1]:%u; IPv4 remains available\n",
		        (unsigned)port);
		printf("Slidescape pathology archive listening on http://127.0.0.1:%u\n", (unsigned)port);
	} else {
		printf("Slidescape pathology archive listening on http://localhost:%u (127.0.0.1 and ::1)\n",
		       (unsigned)port);
	}
	printf("Repository: %s\n", repository->root);
	printf("QIDO and Part 10 instance metadata/negotiated frame WADO are enabled on %d worker threads; other routes return 501.\n",
	       thread_pool_get_active_worker_thread_count(&global_thread_pool));
	fflush(stdout);

	archive_socket_t wake = ARCHIVE_INVALID_SOCKET;
	archive_socket_t listeners[2] = {ipv4_server, ipv6_server};
	bool success = archive_open_wakeup(&wake) && archive_serve_connections(listeners, wake, repository, &index, max_requests);
	thread_pool_wait_for_completion(&global_thread_pool);
	if (wake != ARCHIVE_INVALID_SOCKET) {
		archive_socket_close(wake);
	}
	if (archive_wake_sender != ARCHIVE_INVALID_SOCKET) {
		archive_socket_close(archive_wake_sender);
	}
	archive_socket_close(ipv4_server);
	if (ipv6_server != ARCHIVE_INVALID_SOCKET) {
		archive_socket_close(ipv6_server);
	}
	archive_index_destroy(&index);
	archive_instance_provider_shutdown();
	archive_socket_shutdown();
	return success ? 0 : 1;
}
