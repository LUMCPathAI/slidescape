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

// Wildcard ('*' and '?') matching and expansion of file paths.
//
// On macOS and Linux the shell expands wildcards before the program starts, but on Windows the
// command prompt and PowerShell pass them through literally. Use expand_wildcard_paths() to
// expand command-line inputs on platforms where the shell doesn't do it.

#pragma once
#ifndef WILDCARD_H
#define WILDCARD_H

#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

// Matches a name against a pattern containing '*' (any sequence, including empty) and '?' (any single character).
bool wildcard_match(const char* pattern, const char* name, bool case_insensitive);

// Returns true if the last path component (the file name) contains '*' or '?'.
bool path_has_wildcards(const char* path);

// Expands paths whose file name contains wildcards into the matching files and directories, in sorted order.
// - Only the last path component may contain wildcards (e.g. "C:\slides\*.mrxs", not "C:\*\slide.mrxs").
// - Like the shell, '*' and '?' don't match a leading '.' unless the pattern itself starts with '.'.
// - Paths without wildcards, and patterns that match nothing, are passed through unchanged
//   (so that the caller can report the missing file).
// Returns a new stb_ds array of heap-allocated strings; release it with free_expanded_paths().
char** expand_wildcard_paths(const char** paths, i32 path_count, bool case_insensitive);
void free_expanded_paths(char** expanded_paths);

#ifdef __cplusplus
}
#endif

#endif // WILDCARD_H
