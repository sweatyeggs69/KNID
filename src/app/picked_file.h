#pragma once
// Files chosen in the system file picker. On Android the picker hands back content:// URIs, not
// paths, so a picked file is copied into the app's own storage before use, and exports are
// written to a local file first and then copied out. On other platforms these pass paths through.
#include <filesystem>
#include <string>

namespace knid::picked_file {

bool is_uri(const std::string& picked);

// The picked file as a local path: the path itself, or for a URI a copy at `copy_to`.
// Empty on failure, with *error set.
std::filesystem::path local(const std::string& picked, const std::filesystem::path& copy_to, std::string* error);

// Copies a finished local file to the picked URI (export). For a plain path this does nothing.
bool deliver(const std::filesystem::path& local_file, const std::string& picked, std::string* error);

}  // namespace knid::picked_file
