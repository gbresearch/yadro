// Copyright (C) 2026, Gene Bushuyev. Boost Software License, Version 1.0.
#pragma once

#include "gbwin.h"
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace gb::yadro::util {
    namespace path_detail {
        using path = std::filesystem::path;

        class invalid_path : public std::invalid_argument {
        public:
            using std::invalid_argument::invalid_argument;
        };

#if defined(GBWINDOWS)
        inline bool separator(wchar_t c) { return c == L'\\' || c == L'/'; }

        // Return the length of the volume name (C: or \\server\share).
        inline size_t volume(std::wstring_view s) {
            if (s.size() >= 3 && ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'a' && s[0] <= L'z'))
                && s[1] == L':' && separator(s[2])) return 2;
            if (s.size() > 2 && separator(s[0]) && separator(s[1])) {
                auto end = s.find_first_of(L"\\/", 2);
                if (end != s.npos && end > 2 && end + 1 < s.size() && !separator(s[end + 1])) {
                    auto server = s.substr(2, end - 2);
                    auto next = s.find_first_of(L"\\/", end + 1);
                    auto share = s.substr(end + 1, next == s.npos ? next : next - end - 1);
                    if (server != L"." && server != L"?" && server != L".." && share != L"." && share != L"..")
                        return next == s.npos ? s.size() : next;
                }
            }
            return 0;
        }

        inline void validate_text(std::wstring_view s) {
            if (s.empty() || s.find(L'\0') != s.npos) throw invalid_path("empty path or embedded NUL");
            for (size_t i = 0; i < s.size(); ++i) {
                if (s[i] >= 0xd800 && s[i] <= 0xdbff) {
                    if (++i < s.size() && s[i] >= 0xdc00 && s[i] <= 0xdfff) continue;
                    throw invalid_path("unpaired UTF-16 surrogate");
                }
                if (s[i] >= 0xdc00 && s[i] <= 0xdfff) throw invalid_path("unpaired UTF-16 surrogate");
            }
        }

        inline bool ordinal_equal(std::wstring_view a, std::wstring_view b) {
            return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
        }

        inline void validate_components(std::wstring_view s, size_t root) {
            for (size_t i = root == 2 ? 3 : 2; i < s.size();) {
                auto end = s.find(L'\\', i);
                auto part = s.substr(i, end == s.npos ? end : end - i);
                if (part.size() > 255 || part.find_first_of(L"<>:\"|?*") != s.npos ||
                    std::any_of(part.begin(), part.end(), [](wchar_t c) { return c < 32; }))
                    throw invalid_path("invalid filesystem component");
                if (i > root) {
                    auto stem = part.substr(0, part.find(L'.'));
                    while (stem.ends_with(L' ')) stem.remove_suffix(1);
                    for (auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
                        if (ordinal_equal(stem, reserved)) throw invalid_path("DOS device");
                    if (stem.size() == 4 && (ordinal_equal(stem.substr(0, 3), L"COM") ||
                        ordinal_equal(stem.substr(0, 3), L"LPT")) &&
                        std::wstring_view(L"123456789\u00b9\u00b2\u00b3").find(stem.back()) != s.npos)
                        throw invalid_path("DOS device");
                }
                if (end == s.npos) break;
                i = end + 1;
            }
        }

        inline path absolute_logical(std::wstring s) {
            validate_text(s);
            const bool extended = s.starts_with(L"\\\\?\\");
            if (extended) {
                s.erase(0, 4);
                if (s.size() >= 4 && ordinal_equal(std::wstring_view(s).substr(0, 4), L"UNC\\"))
                    s.replace(0, 4, L"\\\\");
                else if (s.size() < 3 || s[1] != L':') throw invalid_path("unsupported extended namespace");
            }
            if (!volume(s)) throw invalid_path("absolute drive or UNC path required");
            DWORD size = GetFullPathNameW(s.c_str(), 0, nullptr, nullptr);
            if (!size) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "GetFullPathNameW");
            std::wstring full(size, L'\0');
            auto count = GetFullPathNameW(s.c_str(), size, full.data(), nullptr);
            if (!count) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "GetFullPathNameW");
            if (count >= size) throw invalid_path("unstable absolute path length");
            full.resize(count);
            if (extended && full != s) throw invalid_path("extended spelling changes under ordinary normalization");
            auto root = volume(full);
            if (!root) throw invalid_path("unsupported normalized namespace");
            if (root != 2) {
                const auto start = full.find(L'\\', 2) + 1;
                auto share = std::wstring_view(full).substr(start, root - start);
                if (ordinal_equal(share, L"PIPE") || ordinal_equal(share, L"MAILSLOT"))
                    throw invalid_path("IPC namespace");
            }
            validate_components(full, root);
            return path(std::move(full));
        }
#endif
    }

    // Ordinary absolute spelling for keys and diagnostics. Only relative inputs use the base.
    // Convert an extended base first, before joining a separate ordinary reference.
    inline std::filesystem::path logical_file_path(const std::filesystem::path& input,
        const std::filesystem::path& absolute_base) {
#if defined(GBWINDOWS)
        const auto& s = input.native();
        path_detail::validate_text(s);
        if (path_detail::volume(s) || s.starts_with(L"\\\\?\\")) return path_detail::absolute_logical(s);
        if (input.has_root_name() || (s.size() > 1 && path_detail::separator(s[0]) && path_detail::separator(s[1])))
            throw path_detail::invalid_path("drive-relative or unsupported namespace");
        auto base = path_detail::absolute_logical(absolute_base.native());
        if (input.has_root_directory()) {
            auto root = base.native().substr(0, path_detail::volume(base.native()));
            return path_detail::absolute_logical(root + s);
        }
        return path_detail::absolute_logical((base / input).native());
#else
        if (input.empty() || input.native().find('\0') != std::string::npos)
            throw path_detail::invalid_path("empty path or embedded NUL");
        if (input.is_absolute()) return input;
        if (!absolute_base.is_absolute() || absolute_base.native().find('\0') != std::string::npos)
            throw path_detail::invalid_path("valid absolute base required");
        return absolute_base / input;
#endif
    }

    // Use this spelling at the OS boundary only. It must never become a stored reference.
    inline std::filesystem::path native_file_path(const std::filesystem::path& absolute_logical) {
#if defined(GBWINDOWS)
        const auto& s = absolute_logical.native();
        if (!path_detail::volume(s) || path_detail::absolute_logical(s).native() != s)
            throw path_detail::invalid_path("normalized ordinary absolute path required");
        if (s.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + s.substr(2);
        return L"\\\\?\\" + s;
#else
        return logical_file_path(absolute_logical, {});
#endif
    }

    struct logical_path_less {
        bool operator()(const std::filesystem::path& left, const std::filesystem::path& right) const {
#if defined(GBWINDOWS)
            const auto& a = left.native();
            const auto& b = right.native();
            if (a.empty() || b.empty()) return a.empty() && !b.empty();
            int result = CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE);
            if (!result) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "CompareStringOrdinal");
            return result == CSTR_LESS_THAN;
#else
            return left.native() < right.native();
#endif
        }
    };

    inline std::filesystem::path resolve_file_reference(const std::filesystem::path& permitted_root,
        const std::filesystem::path& relative_reference) {
        if (relative_reference.empty() || relative_reference.has_root_path())
            throw path_detail::invalid_path("relative reference required");
        auto root = logical_file_path(permitted_root, {});
#if defined(GBWINDOWS)
        // A final prefix check cannot detect an attempted ascent above a volume root:
        // Windows has already clamped that ascent by the time it returns the absolute name.
        size_t depth = 0;
        for (const auto& part : relative_reference) {
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                if (!depth) throw path_detail::invalid_path("reference escapes root");
                --depth;
            } else ++depth;
        }
#else
        for (const auto& part : relative_reference)
            if (part == "..") throw path_detail::invalid_path("parent component in reference");
#endif
        auto result = logical_file_path(relative_reference, root);
        auto entry = result.begin();
        for (const auto& part : root) {
            if (part.empty()) continue;
            if (entry == result.end() || logical_path_less{}(part, *entry) || logical_path_less{}(*entry, part))
                throw path_detail::invalid_path("reference outside root");
            ++entry;
        }
        return result;
    }

    namespace path_detail {
        inline std::string display_path(const path& value) {
            try {
                auto utf8 = value.generic_u8string();
                return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
            } catch (const std::system_error&) {
                return "<invalid path encoding>";
            }
        }

        inline path logical_for_io(const path& input) {
            return logical_file_path(input, input.is_absolute() ? path{} : std::filesystem::current_path());
        }
    }
}
