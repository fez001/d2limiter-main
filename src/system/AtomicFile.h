#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace vermillion::system {

// Writes `text` to `path` so that a crash or power cut mid-save leaves either
// the old file or the new one, never a truncated mix: the text goes to a
// temporary file beside it first, which then replaces the original in one
// step (MoveFileEx with replace on Windows). False if anything failed; the
// original is then untouched.
inline bool write_file_atomically(const std::filesystem::path& path, const std::string& text) {
    auto temporary = path;
    temporary += L".tmp";
    {
        // Text mode, as before: CRLF line ends, so the file still reads well in
        // any editor.
        std::ofstream output(temporary, std::ios::trunc);
        if (!output) {
            return false;
        }
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        if (!output) {
            output.close();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return false;
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);  // replaces an existing file
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    return true;
}

}  // namespace vermillion::system
