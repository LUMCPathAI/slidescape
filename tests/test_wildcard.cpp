#include "common.h"
#include "doctest.h"

#include "wildcard.h"
#include "test_temp.h"

#include <string>

TEST_CASE("wildcard_match handles '*' and '?'") {
	CHECK(wildcard_match("*.mrxs", "slide.mrxs", false));
	CHECK_FALSE(wildcard_match("*.mrxs", "slide.mrxs.xml", false));
	CHECK(wildcard_match("*", "", false));
	CHECK(wildcard_match("*", "anything", false));
	CHECK(wildcard_match("case_??.tiff", "case_01.tiff", false));
	CHECK_FALSE(wildcard_match("case_??.tiff", "case_1.tiff", false));
	CHECK(wildcard_match("a*b*c", "aXXbYYc", false));
	CHECK(wildcard_match("a*b*c", "abcbc", false));
	CHECK_FALSE(wildcard_match("a*b*c", "abcbd", false));
	CHECK(wildcard_match("**x", "x", false));
	CHECK_FALSE(wildcard_match("", "x", false));
	CHECK(wildcard_match("", "", false));
}

TEST_CASE("wildcard_match case sensitivity") {
	CHECK_FALSE(wildcard_match("*.MRXS", "slide.mrxs", false));
	CHECK(wildcard_match("*.MRXS", "slide.mrxs", true));
	CHECK(wildcard_match("Slide?.Xml", "slide1.xml", true));
}

TEST_CASE("path_has_wildcards only looks at the file name") {
	CHECK(path_has_wildcards("slides/*.mrxs"));
	CHECK(path_has_wildcards("C:\\slides\\case_?.tiff"));
	CHECK_FALSE(path_has_wildcards("slides/case.mrxs"));
	CHECK_FALSE(path_has_wildcards("sl*des/case.mrxs"));
}

static void write_empty_file(const std::string& path) {
	FILE* fp = fopen(path.c_str(), "wb");
	REQUIRE(fp != NULL);
	fclose(fp);
}

TEST_CASE("expand_wildcard_paths expands matching files in sorted order") {
	char directory[1024];
	REQUIRE(slidescape_test_make_temp_directory(directory, sizeof(directory), "wildcard"));
	std::string dir = std::string(directory) + "/";
	write_empty_file(dir + "b.xml");
	write_empty_file(dir + "a.xml");
	write_empty_file(dir + "c.geojson");
	write_empty_file(dir + ".hidden.xml");

	std::string pattern_xml = dir + "*.xml";
	std::string pattern_none = dir + "*.tiff";
	std::string plain = dir + "c.geojson";
	const char* inputs[] = { pattern_xml.c_str(), plain.c_str(), pattern_none.c_str() };
	char** expanded = expand_wildcard_paths(inputs, 3, false);
	REQUIRE(arrlen(expanded) == 4);
	CHECK(std::string(expanded[0]) == dir + "a.xml");
	CHECK(std::string(expanded[1]) == dir + "b.xml");
	CHECK(std::string(expanded[2]) == plain);       // no wildcard: passed through
	CHECK(std::string(expanded[3]) == pattern_none); // no match: passed through
	free_expanded_paths(expanded);

	std::string pattern_hidden = dir + ".*.xml";
	const char* hidden_inputs[] = { pattern_hidden.c_str() };
	expanded = expand_wildcard_paths(hidden_inputs, 1, false);
	REQUIRE(arrlen(expanded) == 1);
	CHECK(std::string(expanded[0]) == dir + ".hidden.xml");
	free_expanded_paths(expanded);

	remove((dir + "a.xml").c_str());
	remove((dir + "b.xml").c_str());
	remove((dir + "c.geojson").c_str());
	remove((dir + ".hidden.xml").c_str());
	rmdir(directory);
}
