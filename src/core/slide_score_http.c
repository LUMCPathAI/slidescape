/*
  Slidescape, a whole-slide image viewer for digital pathology.
  Copyright (C) 2019-2024  Pieter Valkema

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <https://www.gnu.org/licenses/>.
*/

#include "remote.h"
#include "remote_url.h"

static bool remote_build_credential_headers(char* headers, size_t headers_size,
		const char* api_token, const char* cookie_header) {
	if (!headers || headers_size == 0 ||
	    (api_token && strpbrk(api_token, "\r\n")) ||
	    (cookie_header && strpbrk(cookie_header, "\r\n"))) {
		return false;
	}
	headers[0] = '\0';
	size_t used = 0;
	if (api_token && api_token[0]) {
		i32 written = snprintf(headers + used, headers_size - used,
		                       "Authorization: Bearer %s\r\n", api_token);
		if (written < 0 || (size_t)written >= headers_size - used) return false;
		used += (size_t)written;
	}
	if (cookie_header && cookie_header[0]) {
		i32 written = snprintf(headers + used, headers_size - used,
		                       "Cookie: %s\r\n", cookie_header);
		if (written < 0 || (size_t)written >= headers_size - used) return false;
	}
	return true;
}

http_response_t* remote_connection_request(tls_connection_t* connection, const char* host, const char* path, const char* api_token, const char* cookie_header, bool close_after_request) {
    char headers[6144] = "";
	if (!remote_build_credential_headers(headers, sizeof(headers), api_token, cookie_header)) return NULL;
    return remote_connection_request_with_headers(connection, host, path,
                                                  "application/json,image/jpeg,*/*",
                                                  headers, close_after_request);
}

http_response_t* open_remote_uri_with_extra_headers_and_options(
		const char* uri, const char* api_token, const char* cookie_header,
		const remote_request_options_t* options) {
	remote_request_set_error(options, HTTP_RESPONSE_ERROR_NONE);

    remote_url_t url_info = {};
    if (!remote_url_parse(&url_info, uri)) {
        console_print_error("Error parsing URI \"%s\"\n", uri);
		remote_request_set_error(options, HTTP_RESPONSE_ERROR_INVALID_REQUEST);
        return NULL;
    }
	if (!remote_url_protocol_equals(url_info.protocol, "https")) {
		console_print_error("Refusing non-HTTPS remote URI\n");
		remote_request_set_error(options, HTTP_RESPONSE_ERROR_INVALID_REQUEST);
		return NULL;
	}

	char headers[6144];
	if (!remote_build_credential_headers(headers, sizeof(headers), api_token, cookie_header)) {
		console_print_error("Remote HTTP credentials are invalid or too large\n");
		remote_request_set_error(options, HTTP_RESPONSE_ERROR_INVALID_REQUEST);
		return NULL;
	}

	console_print_verbose("Sending remote HTTP request; credentials and URI are redacted.\n");

    i32 portno = atoi(url_info.port);
    tls_connection_t* connection = remote_connection_open_http(url_info.site, portno, true);
    if (!connection) {
		remote_request_set_error(options, HTTP_RESPONSE_ERROR_CONNECTION);
        return NULL;
    }

	http_response_t* response = remote_connection_request_with_headers_and_options(
		connection, url_info.host_header, url_info.path,
		"application/json,image/jpeg,*/*", headers, true, options);
	remote_connection_close_and_free(connection);
    return response;
}

http_response_t* open_remote_uri_with_extra_headers(const char* uri, const char* api_token,
		const char* cookie_header) {
	return open_remote_uri_with_extra_headers_and_options(uri, api_token, cookie_header, NULL);
}

http_response_t* open_remote_uri(app_state_t *app_state, const char *uri, const char* api_token) {
    (void)app_state;
    return open_remote_uri_with_extra_headers(uri, api_token, NULL);
}
