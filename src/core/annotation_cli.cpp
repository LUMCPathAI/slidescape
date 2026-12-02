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

// Batch annotation processing from the command line:
//   slidescape --convert-annotations <files/directories...> --to geojson|xml [options]
//   slidescape --measure-annotations <files/directories...> --csv <filename> [options]

#include "common.h"
#include "platform.h"
#include "viewer.h"
#include "annotation.h"
#include "stringutils.h"
#include "listing.h"

#include <sys/stat.h>
#include <errno.h>
#if WINDOWS
#include <direct.h>
#include "win32_utils.h"
#endif

typedef struct cli_annotation_input_t {
	char path[1024];
	char relative_dir[1024]; // subdirectory relative to the input directory it was found in (with trailing separator, or empty)
	bool is_slide;
} cli_annotation_input_t;

static bool cli_is_annotation_filename(const char* filename) {
	return annotation_format_from_filename(filename) != ANNOTATION_FILE_FORMAT_NONE;
}

static const char* cli_get_filename_part(const char* path) {
	const char* result = path;
	for (const char* c = path; *c; ++c) {
		if (*c == '/' || *c == '\\') result = c + 1;
	}
	return result;
}

static void cli_get_directory_part(const char* path, char* buffer, size_t buffer_size) {
	const char* filename = cli_get_filename_part(path);
	size_t len = (size_t)(filename - path);
	if (len >= buffer_size) len = buffer_size - 1;
	memcpy(buffer, path, len);
	buffer[len] = '\0';
}

static void cli_join_path(char* buffer, size_t buffer_size, const char* dir, const char* name) {
	size_t dir_len = strlen(dir);
	bool need_separator = dir_len > 0 && dir[dir_len-1] != '/' && dir[dir_len-1] != '\\';
	snprintf(buffer, buffer_size, "%s%s%s", dir, need_separator ? PATH_SEP : "", name);
}

static int cli_compare_inputs(const void* a, const void* b) {
	return strcmp(((const cli_annotation_input_t*)a)->path, ((const cli_annotation_input_t*)b)->path);
}

// Collect annotation files (.xml, .geojson, .json) in a directory, optionally descending into subdirectories.
static void cli_collect_directory(cli_annotation_input_t** inputs, const char* directory, const char* relative_dir, bool recursive) {
	// Copy the names first: the listing's filename buffer is only valid until the next call.
	char** names = NULL;
	directory_listing_t* listing = create_directory_listing_and_find_first_file(directory, NULL);
	if (listing) {
		do {
			const char* name = get_current_filename_from_directory_listing(listing);
			if (name && name[0] != '\0' && strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
				arrput(names, strdup(name));
			}
		} while (find_next_file(listing));
		close_directory_listing(listing);
	}
	for (i32 i = 0; i < arrlen(names); ++i) {
		const char* name = names[i];
		char full_path[1024];
		cli_join_path(full_path, sizeof(full_path), directory, name);
		if (is_directory(full_path)) {
			if (recursive) {
				char sub_relative_dir[1024];
				snprintf(sub_relative_dir, sizeof(sub_relative_dir), "%s%s" PATH_SEP, relative_dir, name);
				cli_collect_directory(inputs, full_path, sub_relative_dir, recursive);
			}
		} else if (cli_is_annotation_filename(name)) {
			cli_annotation_input_t input = {};
			copy_cstring(input.path, full_path, sizeof(input.path));
			copy_cstring(input.relative_dir, relative_dir, sizeof(input.relative_dir));
			arrput(*inputs, input);
		}
		free(names[i]);
	}
	arrfree(names);
}

// Expand the command-line inputs into a list of annotation files and slides.
static cli_annotation_input_t* cli_collect_inputs(const char** command_inputs, bool recursive) {
	cli_annotation_input_t* inputs = NULL;
	for (i32 i = 0; i < arrlen(command_inputs); ++i) {
		const char* path = command_inputs[i];
		if (is_directory(path)) {
			i32 first = (i32)arrlen(inputs);
			cli_collect_directory(&inputs, path, "", recursive);
			i32 count = (i32)arrlen(inputs) - first;
			if (count > 1) {
				qsort(inputs + first, count, sizeof(cli_annotation_input_t), cli_compare_inputs);
			} else if (count == 0) {
				console_print_error("No annotation files found in directory '%s'%s\n", path, recursive ? "" : " (use --recursive to search subdirectories)");
			}
		} else {
			cli_annotation_input_t input = {};
			copy_cstring(input.path, path, sizeof(input.path));
			input.is_slide = !cli_is_annotation_filename(path);
			arrput(inputs, input);
		}
	}
	return inputs;
}

// Find the annotation file belonging to a slide (same name, with an .xml, .geojson or .json extension).
static bool cli_find_sidecar_annotations(const char* slide_path, char* buffer, size_t buffer_size) {
	const char* extensions[] = { "xml", "geojson", "json" };
	for (i32 i = 0; i < COUNT(extensions); ++i) {
		copy_cstring(buffer, slide_path, buffer_size);
		replace_file_extension(buffer, (i32)buffer_size, extensions[i]);
		if (strcmp(buffer, slide_path) != 0 && file_exists(buffer)) {
			return true;
		}
	}
	buffer[0] = '\0';
	return false;
}

static bool cli_make_directory(const char* path) {
#if WINDOWS
	wchar_t path_wide[1024];
	win32_string_widen(path, COUNT(path_wide), path_wide);
	return _wmkdir(path_wide) == 0 || errno == EEXIST;
#else
	return mkdir(path, 0755) == 0 || errno == EEXIST;
#endif
}

// Create a directory and any missing parent directories (like mkdir -p).
static bool cli_make_directories(const char* path) {
	char buffer[1024];
	copy_cstring(buffer, path, sizeof(buffer));
	size_t len = strlen(buffer);
	for (size_t i = 1; i < len; ++i) {
		if (buffer[i] == '/' || buffer[i] == '\\') {
			if (i > 0 && buffer[i-1] == ':') continue; // Windows drive letter, e.g. 'C:\'
			char saved = buffer[i];
			buffer[i] = '\0';
			if (!is_directory(buffer)) cli_make_directory(buffer);
			buffer[i] = saved;
		}
	}
	if (!is_directory(buffer)) cli_make_directory(buffer);
	return is_directory(buffer);
}

static bool cli_is_same_file(const char* a, const char* b) {
#if WINDOWS
	char full_a[1024], full_b[1024];
	if (_fullpath(full_a, a, sizeof(full_a)) && _fullpath(full_b, b, sizeof(full_b))) {
		return _stricmp(full_a, full_b) == 0;
	}
	return strcmp(a, b) == 0;
#else
	struct stat st_a, st_b;
	if (stat(a, &st_a) == 0 && stat(b, &st_b) == 0) {
		return st_a.st_dev == st_b.st_dev && st_a.st_ino == st_b.st_ino;
	}
	return strcmp(a, b) == 0;
#endif
}

static bool cli_string_in_list(const char* string, const char** list) {
	for (i32 i = 0; i < arrlen(list); ++i) {
		if (strcmp(string, list[i]) == 0) return true;
	}
	return false;
}

// Apply --include-group / --exclude-group (matched against the group names in the file), then --rename-group.
static void cli_apply_group_options(annotation_set_t* annotation_set, app_command_annotations_t* opts) {
	bool have_include = arrlen(opts->include_groups) > 0;
	bool have_exclude = arrlen(opts->exclude_groups) > 0;
	if (have_include || have_exclude) {
		for (i32 i = annotation_set->active_annotation_count - 1; i >= 0; --i) {
			annotation_t* annotation = get_active_annotation(annotation_set, i);
			const char* group_name = annotation_set->stored_groups[annotation->group_id].name;
			bool keep = !have_include || cli_string_in_list(group_name, opts->include_groups);
			if (have_exclude && cli_string_in_list(group_name, opts->exclude_groups)) {
				keep = false;
			}
			if (!keep) {
				delete_annotation(annotation_set, i);
			}
		}
	}

	for (i32 rename_index = 0; rename_index < arrlen(opts->rename_groups); ++rename_index) {
		const char* rename = opts->rename_groups[rename_index];
		const char* equals = strchr(rename, '=');
		char old_name[256];
		size_t old_len = MIN((size_t)(equals - rename), sizeof(old_name) - 1);
		memcpy(old_name, rename, old_len);
		old_name[old_len] = '\0';
		const char* new_name = equals + 1;

		i32 old_group = find_annotation_group(annotation_set, old_name);
		if (old_group < 0 || annotation_set->stored_groups[old_group].deleted) {
			continue; // group not present in this file
		}
		i32 existing_group = find_annotation_group(annotation_set, new_name);
		if (existing_group >= 0 && existing_group != old_group && !annotation_set->stored_groups[existing_group].deleted) {
			// The new name already exists: merge the old group into it.
			for (i32 i = 0; i < annotation_set->active_annotation_count; ++i) {
				annotation_t* annotation = get_active_annotation(annotation_set, i);
				if (annotation->group_id == old_group) {
					annotation->group_id = existing_group;
				}
			}
			annotation_set->stored_groups[old_group].deleted = true; // not written to the output file
		} else {
			copy_cstring(annotation_set->stored_groups[old_group].name, new_name, sizeof(annotation_set->stored_groups[old_group].name));
		}
	}
}

// Load an annotation file into the scene's annotation set (unloading any previous annotations).
// mpp: scale factor from file coordinates (pixels) to world coordinates; 1.0 keeps pixel coordinates as-is.
static bool cli_load_annotation_file(app_state_t* app_state, const char* path, float mpp) {
	annotation_set_t* annotation_set = &app_state->scene.annotation_set;
	unload_and_reinit_annotations(annotation_set);
	annotation_set->mpp = V2F(mpp, mpp);
	return load_annotations(app_state, path);
}

int annotation_cli_convert(app_state_t* app_state) {
	app_command_annotations_t* opts = &app_state->command.annotations_command;
	annotation_file_format_enum output_format = opts->output_format;
	const char* output_extension = annotation_format_default_extension(output_format);
	const char* postfix = opts->postfix ? opts->postfix : "";

	cli_annotation_input_t* inputs = cli_collect_inputs(app_state->command.inputs, opts->recursive);
	char** written_paths = NULL; // to detect multiple inputs mapping onto the same output file
	i32 converted_count = 0;
	i32 skipped_count = 0;
	i32 failed_count = 0;

	for (i32 input_index = 0; input_index < arrlen(inputs); ++input_index) {
		cli_annotation_input_t* input = inputs + input_index;

		char annotation_path[1024];
		if (input->is_slide) {
			if (!file_exists(input->path)) {
				console_print_error("Error: '%s' does not exist\n", input->path);
				++failed_count;
				continue;
			}
			if (!cli_find_sidecar_annotations(input->path, annotation_path, sizeof(annotation_path))) {
				console_print_error("Skipped '%s': no annotation file (.xml, .geojson or .json) found next to the slide\n", input->path);
				++skipped_count;
				continue;
			}
		} else {
			if (!file_exists(input->path)) {
				console_print_error("Error: '%s' does not exist\n", input->path);
				++failed_count;
				continue;
			}
			copy_cstring(annotation_path, input->path, sizeof(annotation_path));
		}

		// Determine the output filename: <output dir or input dir>/<relative dir>/<name><postfix>.<ext>
		char output_dir[1024];
		if (opts->output_dir) {
			cli_join_path(output_dir, sizeof(output_dir), opts->output_dir, input->relative_dir);
		} else {
			cli_get_directory_part(annotation_path, output_dir, sizeof(output_dir));
		}
		char stem[512];
		copy_cstring(stem, cli_get_filename_part(annotation_path), sizeof(stem));
		char* dot = strrchr(stem, '.');
		if (dot && dot != stem) *dot = '\0';
		char output_name[600];
		snprintf(output_name, sizeof(output_name), "%s%s.%s", stem, postfix, output_extension);
		char output_path[2048];
		cli_join_path(output_path, sizeof(output_path), output_dir, output_name);

		bool already_written_this_run = false;
		for (i32 i = 0; i < arrlen(written_paths); ++i) {
			if (strcmp(written_paths[i], output_path) == 0) {
				already_written_this_run = true;
				break;
			}
		}
		if (already_written_this_run) {
			console_print_error("Error: '%s' would be written to '%s', which was already written from another input in this run (use --postfix to keep them apart)\n", annotation_path, output_path);
			++failed_count;
			continue;
		}

		if (file_exists(output_path)) {
			if (cli_is_same_file(output_path, annotation_path)) {
				console_print_error("Skipped '%s': output would overwrite the input file (use --postfix or --output-dir)\n", annotation_path);
				++skipped_count;
				continue;
			}
			if (opts->skip_existing) {
				console_print("Skipped '%s': output file '%s' already exists\n", annotation_path, output_path);
				++skipped_count;
				continue;
			}
		}

		// Conversion keeps pixel coordinates unchanged, so no slide (resolution) is needed.
		if (!cli_load_annotation_file(app_state, annotation_path, 1.0f)) {
			console_print_error("Error: could not load annotations from '%s'\n", annotation_path);
			++failed_count;
			continue;
		}
		annotation_set_t* annotation_set = &app_state->scene.annotation_set;
		cli_apply_group_options(annotation_set, opts);

		// Warn about information that the output format cannot represent.
		if (output_format == ANNOTATION_FILE_FORMAT_GEOJSON) {
			i32 annotations_with_features = 0;
			for (i32 i = 0; i < annotation_set->active_annotation_count; ++i) {
				annotation_t* annotation = get_active_annotation(annotation_set, i);
				for (i32 f = 0; f < annotation_set->stored_feature_count; ++f) {
					if (annotation->features[f] != 0.0f) {
						++annotations_with_features;
						break;
					}
				}
			}
			if (annotations_with_features > 0) {
				console_print("   Warning: feature values of %d annotation(s) are not stored in GeoJSON and will be lost\n", annotations_with_features);
			}
		} else if (output_format == ANNOTATION_FILE_FORMAT_ASAP_XML) {
			i32 polyline_count = 0;
			for (i32 i = 0; i < annotation_set->active_annotation_count; ++i) {
				annotation_t* annotation = get_active_annotation(annotation_set, i);
				if (annotation->type == ANNOTATION_LINE && annotation->coordinate_count > 2) {
					++polyline_count;
				}
			}
			if (polyline_count > 0) {
				console_print("   Warning: %d polyline(s) are written with type 'PolyLine', which ASAP itself does not support\n", polyline_count);
			}
		}

		if (!is_directory(output_dir) && output_dir[0] != '\0' && !cli_make_directories(output_dir)) {
			console_print_error("Error: could not create output directory '%s'\n", output_dir);
			++failed_count;
			continue;
		}

		if (output_format == ANNOTATION_FILE_FORMAT_GEOJSON) {
			save_geojson_annotations(annotation_set, output_path);
		} else {
			save_asap_xml_annotations(annotation_set, output_path);
		}
		if (!file_exists(output_path)) {
			console_print_error("Error: could not write '%s'\n", output_path);
			++failed_count;
			continue;
		}
		console_print("Converted '%s' -> '%s' (%d annotations)\n", annotation_path, output_path, annotation_set->active_annotation_count);
		arrput(written_paths, strdup(output_path));
		++converted_count;
	}

	unload_and_reinit_annotations(&app_state->scene.annotation_set);
	console_print("Done: %d converted, %d skipped, %d failed\n", converted_count, skipped_count, failed_count);
	for (i32 i = 0; i < arrlen(written_paths); ++i) free(written_paths[i]);
	arrfree(written_paths);
	arrfree(inputs);
	return (failed_count > 0 || (converted_count + skipped_count) == 0) ? 1 : 0;
}

static void cli_csv_write_string(FILE* fp, const char* string) {
	bool need_quotes = false;
	for (const char* c = string; *c; ++c) {
		if (*c == ',' || *c == '"' || *c == '\n' || *c == '\r') {
			need_quotes = true;
			break;
		}
	}
	if (!need_quotes) {
		fputs(string, fp);
		return;
	}
	fputc('"', fp);
	for (const char* c = string; *c; ++c) {
		if (*c == '"') fputc('"', fp);
		fputc(*c, fp);
	}
	fputc('"', fp);
}

int annotation_cli_measure(app_state_t* app_state) {
	app_command_annotations_t* opts = &app_state->command.annotations_command;
	const char* csv_path = opts->csv_path;

	// NOTE: an existing CSV file is replaced (--skip-existing does not apply here, since there is only one output file).

	cli_annotation_input_t* inputs = cli_collect_inputs(app_state->command.inputs, opts->recursive);

	FILE* fp = fopen(csv_path, "wb");
	if (!fp) {
		console_print_error("Error: could not open '%s' for writing\n", csv_path);
		arrfree(inputs);
		return 1;
	}
	// Lengths and coordinates are in 'unit'; areas are in 'unit' squared.
	fprintf(fp, "file,annotation,group,type,vertices,length,perimeter,area,centroid_x,centroid_y,unit\n");

	i32 measured_count = 0;
	i32 failed_count = 0;
	bool warned_about_pixel_units = false;

	for (i32 input_index = 0; input_index < arrlen(inputs); ++input_index) {
		cli_annotation_input_t* input = inputs + input_index;
		annotation_set_t* annotation_set = &app_state->scene.annotation_set;
		bool is_mpp_known = false;

		if (input->is_slide) {
			// Load the slide to get its resolution; this also loads the annotation file next to it.
			unload_and_reinit_annotations(annotation_set); // first, so that unloading the image doesn't trigger an autosave
			unload_all_images(app_state);
			if (!load_generic_file(app_state, input->path, 0) || arrlen(app_state->loaded_images) == 0) {
				console_print_error("Error: could not load slide '%s'\n", input->path);
				++failed_count;
				continue;
			}
			image_t* image = app_state->loaded_images[0];
			is_mpp_known = image->is_mpp_known;
			if (annotation_set->active_annotation_count == 0) {
				console_print("No annotations found for '%s'\n", input->path);
			}
		} else {
			if (!file_exists(input->path)) {
				console_print_error("Error: '%s' does not exist\n", input->path);
				++failed_count;
				continue;
			}
			float mpp = (opts->input_mpp > 0.0f) ? opts->input_mpp : 1.0f;
			is_mpp_known = (opts->input_mpp > 0.0f);
			if (!cli_load_annotation_file(app_state, input->path, mpp)) {
				console_print_error("Error: could not load annotations from '%s'\n", input->path);
				++failed_count;
				continue;
			}
		}
		if (!is_mpp_known && !warned_about_pixel_units) {
			if (input->is_slide) {
				console_print("Note: the resolution of slide '%s' is unknown, so its measurements are in pixels\n", input->path);
			} else {
				console_print("Note: measurements for '%s' are in pixels (pass the slide instead, or use --input-mpp)\n", input->path);
			}
			warned_about_pixel_units = true;
		}
		const char* unit = is_mpp_known ? "um" : "px";

		for (i32 i = 0; i < annotation_set->active_annotation_count; ++i) {
			annotation_t* annotation = get_active_annotation(annotation_set, i);
			if (annotation->coordinate_count <= 0) continue;
			const char* group_name = annotation_set->stored_groups[annotation->group_id].name;

			bool closed = annotation_is_closed_coordinate_shape(annotation);
			bool is_point = (annotation->type == ANNOTATION_POINT);
			float length = (!is_point) ? length_for_annotation(annotation) : 0.0f;
			float area = closed ? area_for_annotation(annotation) : 0.0f;
			bounds2f bounds = bounds_for_annotation(annotation);
			v2f centroid = V2F((bounds.min.x + bounds.max.x) * 0.5f, (bounds.min.y + bounds.max.y) * 0.5f);

			cli_csv_write_string(fp, input->path);
			fputc(',', fp);
			cli_csv_write_string(fp, annotation->name);
			fputc(',', fp);
			cli_csv_write_string(fp, group_name);
			fprintf(fp, ",%s,%d,", annotation_type_display_name(annotation), annotation->coordinate_count);
			if (!is_point && !closed) fprintf(fp, "%.3f", length);
			fputc(',', fp);
			if (closed) fprintf(fp, "%.3f", length);
			fputc(',', fp);
			if (closed) fprintf(fp, "%.3f", area);
			fprintf(fp, ",%.3f,%.3f,%s\n", centroid.x, centroid.y, unit);
		}
		console_print("Measured '%s' (%d annotations)\n", input->path, annotation_set->active_annotation_count);
		++measured_count;
	}
	fclose(fp);

	unload_and_reinit_annotations(&app_state->scene.annotation_set);
	unload_all_images(app_state);
	console_print("Done: %d file(s) measured, %d failed; results written to '%s'\n", measured_count, failed_count, csv_path);
	arrfree(inputs);
	return (failed_count > 0 || measured_count == 0) ? 1 : 0;
}
