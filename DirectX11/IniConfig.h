#pragma once

#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <share.h>
#include <string>
#include <string_view>
#include <vector>

class IniConfig {
public:
    IniConfig() = default;

    // Cached pointers refer to the internal buffer.
    // Copying or moving would invalidate those pointers.
    IniConfig(const IniConfig&) = delete;
    IniConfig& operator=(const IniConfig&) = delete;
    IniConfig(IniConfig&&) = delete;
    IniConfig& operator=(IniConfig&&) = delete;

    bool load(const std::filesystem::path& path) {
        std::error_code ec;

        const auto modified_at = std::filesystem::last_write_time(path, ec);

        const bool same_path = path == _path;

        // Skip loading if the file hasn't become newer.
        if (same_path && _loaded && !ec && _has_modified_at && _modified_at >= modified_at)
            return true;

        // Invalidate all cached pointers before changing the buffer.
        _sections.clear();
        _buffer.clear();

        _begin = nullptr;
        _end = nullptr;

        _loaded = false;
        _has_modified_at = false;
        _path = path;

        using File = std::unique_ptr<FILE, decltype(&std::fclose)>;

        File file(_wfsopen(_path.c_str(), L"rb", _SH_DENYWR),  &std::fclose);

        if (!file)
            return false;

        // Determine file size.
        if (_fseeki64(file.get(), 0, SEEK_END) != 0)
            return false;

        const auto file_size = _ftelli64(file.get());

        if (file_size < 0 ||
            static_cast<unsigned long long>(file_size) > _buffer.max_size())
            return false;

        if (_fseeki64(file.get(), 0, SEEK_SET) != 0)
            return false;

        // Read the entire file into a contiguous buffer.
        const auto size = static_cast<std::size_t>(file_size);

        _buffer.resize(size);

        if (size != 0) {
            const auto bytes_read = std::fread(_buffer.data(), 1, size, file.get());

            if (bytes_read != size || std::ferror(file.get())) {
                _buffer.clear();
                return false;
            }
        }

        // Skip UTF-8 BOM if present.
        std::size_t offset = 0;

        if (size >= 3 &&
            static_cast<unsigned char>(_buffer[0]) == 0xEF &&
            static_cast<unsigned char>(_buffer[1]) == 0xBB &&
            static_cast<unsigned char>(_buffer[2]) == 0xBF) {
            offset = 3;
        }

        _begin = _buffer.data() + offset;
        _end = _buffer.data() + size;

        if (!ec) {
            _modified_at = modified_at;
            _has_modified_at = true;
        }

        _loaded = true;
        return true;
    }

    // Returns a view into the internal buffer.
    // No value allocation or copying.
    std::optional<std::string_view> get(std::string_view section, std::string_view key) const
    {
        if (!_loaded || key.empty())
            return std::nullopt;

        // Look for an already cached section.
        for (const auto& cached : _sections) {
            if (iequals(cached.name, section))
                return find_value(cached.begin, key);
        }

        // Section hasn't been requested before.
        Section found{};

        if (!find_section(section, found))
            return std::nullopt;

        // Cache its name and pointer to the first option.
        _sections.push_back(found);

        return find_value(found.begin, key);
    }

private:
    struct Section {
        std::string_view name;
        const char* begin = nullptr;
    };

    std::filesystem::path _path;
    std::filesystem::file_time_type _modified_at{};

    std::string _buffer;
    const char* _begin = nullptr;
    const char* _end = nullptr;

    mutable std::vector<Section> _sections;

    bool _loaded = false;
    bool _has_modified_at = false;

    static char lower(char c) noexcept {
        if (c >= 'A' && c <= 'Z')
            return static_cast<char>(c + ('a' - 'A'));

        return c;
    }

    static bool iequals(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
            return false;

        for (std::size_t i = 0; i < a.size(); ++i) {
            if (lower(a[i]) != lower(b[i]))
                return false;
        }

        return true;
    }

    static std::string_view trim(std::string_view str) noexcept {
        while (!str.empty() && (str.front() == ' ' || str.front() == '\t'))
            str.remove_prefix(1);

        while (!str.empty() && (str.back() == ' ' || str.back() == '\t'))
            str.remove_suffix(1);

        return str;
    }

    const char* line_end(const char* p) const noexcept {
        while (p < _end && *p != '\r' && *p != '\n')
            ++p;

        return p;
    }

    const char* next_line(const char* p) const noexcept {
        while (p < _end && (*p == '\r' || *p == '\n'))
            ++p;

        return p;
    }

    static bool parse_section(std::string_view line, std::string_view& name) noexcept
    {
        line = trim(line);

        if (line.empty() || line.front() != '[')
            return false;

        const auto close = line.find(']');

        if (close == std::string_view::npos)
            return false;

        const auto trailing = trim(line.substr(close + 1));

        if (!trailing.empty() &&
            trailing.front() != ';' &&
            trailing.front() != '#')
            return false;

        name = trim(line.substr(1, close - 1));
        return true;
    }

    // Scans the file only when a previously uncached section is requested.
    bool find_section(std::string_view wanted, Section& result) const noexcept
    {
        // Support global options before the first section.
        if (wanted.empty()) {
            result = {{}, _begin};
            return true;
        }

        for (auto p = _begin; p < _end;) {
            const auto e = line_end(p);

            const std::string_view line(p, static_cast<std::size_t>(e - p));

            std::string_view name;

            if (parse_section(line, name) && iequals(name, wanted)) {
                result = {
                    name,
                    next_line(e)
                };

                return true;
            }

            p = next_line(e);
        }

        return false;
    }

    // Searches only inside the requested section.
    std::optional<std::string_view> find_value(const char* p, std::string_view wanted) const noexcept
    {
        while (p < _end) {
            const auto e = line_end(p);

            auto line = trim(std::string_view(p, static_cast<std::size_t>(e - p)));

            if (!line.empty()) {
                // Stop at the next section.
                std::string_view section_name;

                if (parse_section(line, section_name))
                    return std::nullopt;

                // Ignore full-line comments.
                if (line.front() != ';' && line.front() != '#') {
                    const auto equal = line.find('=');

                    if (equal != std::string_view::npos) {
                        const auto key = trim(line.substr(0, equal));

                        if (iequals(key, wanted)) {
                            return trim(line.substr(equal + 1));
                        }
                    }
                }
            }

            p = next_line(e);
        }

        return std::nullopt;
    }
};
