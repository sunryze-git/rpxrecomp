// Whole-file reads and writes for host tests.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

// Empty when the file cannot be opened.
inline std::string slurp(const std::filesystem::path &path) {
    std::string text;
    if (FILE *file = fopen(path.c_str(), "rb")) {
        char buffer[4096];
        size_t count;
        while ((count = fread(buffer, 1, sizeof buffer, file)) > 0) text.append(buffer, count);
        fclose(file);
    }
    return text;
}

inline void spit(const std::filesystem::path &path, const std::string &text) {
    std::filesystem::create_directories(path.parent_path());
    FILE *file = fopen(path.c_str(), "wb");
    if (!file || fwrite(text.data(), 1, text.size(), file) != text.size() || fclose(file)) {
        fprintf(stderr, "cannot write %s\n", path.c_str());
        abort();
    }
}
