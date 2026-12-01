#include "app/picked_file.h"

#include <SDL3/SDL.h>

#include <system_error>

#include "app/fsutil.h"

namespace knid::picked_file {

bool is_uri(const std::string& picked) { return picked.rfind("content://", 0) == 0; }

std::filesystem::path local(const std::string& picked, const std::filesystem::path& copy_to, std::string* error) {
    if (!is_uri(picked)) return utf8_path(picked);
    size_t size = 0;
    void* data = SDL_LoadFile(picked.c_str(), &size);  // SDL opens content:// URIs on Android
    if (!data) {
        if (error) *error = std::string("Could not read the chosen file: ") + SDL_GetError();
        return {};
    }
    std::error_code ec;
    std::filesystem::create_directories(copy_to.parent_path(), ec);
    const bool ok = SDL_SaveFile(path_utf8(copy_to).c_str(), data, size);
    SDL_free(data);
    if (!ok) {
        if (error) *error = std::string("Could not copy the chosen file: ") + SDL_GetError();
        return {};
    }
    return copy_to;
}

bool deliver(const std::filesystem::path& local_file, const std::string& picked, std::string* error) {
    if (!is_uri(picked)) return true;
    size_t size = 0;
    void* data = SDL_LoadFile(path_utf8(local_file).c_str(), &size);
    if (!data) {
        if (error) *error = std::string("Could not read ") + path_utf8(local_file) + ": " + SDL_GetError();
        return false;
    }
    const bool ok = SDL_SaveFile(picked.c_str(), data, size);
    SDL_free(data);
    if (!ok && error) *error = std::string("Could not write the chosen file: ") + SDL_GetError();
    return ok;
}

}  // namespace knid::picked_file
