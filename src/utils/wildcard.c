/*
  Slidescape, a whole-slide image viewer for digital pathology.
  Copyright (C) 2019-2026  Pieter Valkema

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

#include "common.h"
#include "wildcard.h"

#include <ctype.h>

#if WINDOWS
#include "win32_utils.h"
#else
#include <dirent.h>
#endif

static inline char wildcard_fold(char c, bool case_insensitive) {
	return case_insensitive ? (char)tolower((unsigned char)c) : c;
}

bool wildcard_match(const char* pattern, const char* name, bool case_insensitive) {
	// Iterative matching with backtracking to the most recent '*'.
	const char* star_pattern = NULL;
	const char* star_name = NULL;
	while (*name) {
		if (*pattern == '*') {
			star_pattern = pattern++;
			star_name = name;
		} else if (*pattern == '?' || (*pattern && wildcard_fold(*pattern, case_insensitive) == wildcard_fold(*name, case_insensitive))) {
			++pattern;
			++name;
		} else if (star_pattern) {
			// Let the last '*' absorb one more character and try again.
			pattern = star_pattern + 1;
			name = ++star_name;
		} else {
			return false;
		}
	}
	while (*pattern == '*') ++pattern;
	return *pattern == '\0';
}

static const char* wildcard_get_filename_part(const char* path) {
	const char* result = path;
	for (const char* c = path; *c; ++c) {
		if (*c == '/' || *c == '\\') result = c + 1;
	}
	return result;
}

bool path_has_wildcards(const char* path) {
	const char* filename = wildcard_get_filename_part(path);
	return strchr(filename, '*') != NULL || strchr(filename, '?') != NULL;
}

static char* wildcard_strdup(const char* s) {
	size_t len = strlen(s);
	char* result = (char*)malloc(len + 1);
	memcpy(result, s, len + 1);
	return result;
}

static int wildcard_compare_strings(const void* a, const void* b) {
	return strcmp(*(const char* const*)a, *(const char* const*)b);
}

// Appends all entries in 'directory' whose name matches 'pattern' to *names (as heap-allocated strings).
static void wildcard_list_matching_names(const char* directory, const char* pattern, bool case_insensitive, char*** names) {
	bool pattern_allows_hidden = (pattern[0] == '.');
#if WINDOWS
	char search[1024];
	snprintf(search, sizeof(search), "%s*", directory[0] ? directory : ".\\");
	wchar_t search_wide[1024];
	win32_string_widen(search, COUNT(search_wide), search_wide);
	WIN32_FIND_DATAW find_data;
	HANDLE handle = FindFirstFileW(search_wide, &find_data);
	if (handle == INVALID_HANDLE_VALUE) return;
	do {
		char name[1024];
		win32_string_narrow(find_data.cFileName, name, sizeof(name));
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
		if (name[0] == '.' && !pattern_allows_hidden) continue;
		if (wildcard_match(pattern, name, case_insensitive)) {
			arrput(*names, wildcard_strdup(name));
		}
	} while (FindNextFileW(handle, &find_data));
	FindClose(handle);
#else
	DIR* dir = opendir(directory[0] ? directory : ".");
	if (!dir) return;
	struct dirent* entry;
	while ((entry = readdir(dir)) != NULL) {
		const char* name = entry->d_name;
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
		if (name[0] == '.' && !pattern_allows_hidden) continue;
		if (wildcard_match(pattern, name, case_insensitive)) {
			arrput(*names, wildcard_strdup(name));
		}
	}
	closedir(dir);
#endif
}

char** expand_wildcard_paths(const char** paths, i32 path_count, bool case_insensitive) {
	char** result = NULL;
	for (i32 i = 0; i < path_count; ++i) {
		const char* path = paths[i];
		if (!path_has_wildcards(path)) {
			arrput(result, wildcard_strdup(path));
			continue;
		}
		const char* pattern = wildcard_get_filename_part(path);
		size_t directory_len = (size_t)(pattern - path);
		char directory[1024];
		if (directory_len >= sizeof(directory)) directory_len = sizeof(directory) - 1;
		memcpy(directory, path, directory_len);
		directory[directory_len] = '\0'; // includes the trailing separator, or is empty for the current directory

		char** names = NULL;
		wildcard_list_matching_names(directory, pattern, case_insensitive, &names);
		if (arrlen(names) == 0) {
			arrput(result, wildcard_strdup(path)); // no match: keep the pattern, so the caller can report it
		} else {
			qsort(names, arrlen(names), sizeof(char*), wildcard_compare_strings);
			for (i32 n = 0; n < arrlen(names); ++n) {
				size_t len = directory_len + strlen(names[n]) + 1;
				char* full_path = (char*)malloc(len);
				snprintf(full_path, len, "%s%s", directory, names[n]);
				arrput(result, full_path);
				free(names[n]);
			}
		}
		arrfree(names);
	}
	return result;
}

void free_expanded_paths(char** expanded_paths) {
	for (i32 i = 0; i < arrlen(expanded_paths); ++i) {
		free(expanded_paths[i]);
	}
	arrfree(expanded_paths);
}
