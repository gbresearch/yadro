// Copyright (C) 2026, Gene Bushuyev. Boost Software License, Version 1.0.
#include "../util/filesystem_path.h"
#include "../util/checked_file_read.h"
#include "../util/durable_file.h"
#include "../util/gbtest.h"
#include "../util/time_util.h"
#include <atomic>
#include <cstring>
#include <iterator>
#include <vector>
#if defined(GBWINDOWS)
#include <winioctl.h>
#endif

namespace {
    namespace fs = std::filesystem;
    using namespace gb::yadro::util;

    void refused(auto&& operation) {
        try { operation(); }
        catch (const std::invalid_argument&) { return; }
        gbassert(false, "expected lexical refusal");
    }

    std::string contents(const fs::path& path) {
        checked_file_input in(path);
        std::string result{std::istreambuf_iterator<char>(in), {}};
        in.rethrow_read_failure();
        return result;
    }

    struct path_fixture {
        fs::path parent = [] { auto p = fs::temp_directory_path(); return p.has_filename() ? p : p.parent_path(); }();
        fs::path root;
        path_fixture() {
            static std::atomic<unsigned> serial{};
            root = parent / ("b7-path-" + std::to_string(get_process_id()) + "-" + std::to_string(serial++));
            gbassert(fs::create_directory(native_file_path(root)));
        }
        fs::path directory(bool deep) const {
            auto dir = root / fs::path(u8"storage-\U0001f680");
            if (deep) while (dir.native().size() < 310) dir /= std::string(41, 'd');
            fs::create_directories(native_file_path(dir));
            return dir;
        }
        // Explicit cleanup only on the successful path. Leave failed cases for inspection.
        void finish() const {
            gbassert(root.parent_path() == parent && root.filename().native().starts_with(fs::path("b7-path-").native()));
            gbassert(fs::remove_all(native_file_path(root)) > 0);
            gbassert(!fs::exists(native_file_path(root)));
        }
    };

    GB_TEST(filesystem_path, short_deep_io_and_log_sink) {
        path_fixture fixture;
        for (bool deep : {false, true}) {
            auto dir = fixture.directory(deep);
            auto selector = dir / "session.checkpoint.bin";
            atomic_replace_file(selector, "first");
            atomic_replace_file(selector, "second");
            gbassert(contents(selector) == "second");
            {
                append_only_file app(selector, append_only_file::open_mode::open_existing);
                app.append("-journal");
                app.flush();
            }
            gbassert(contents(selector) == "second-journal");
            auto logfile = dir / "server.log";
            atomic_replace_file(logfile, "obsolete bytes");
            {
                logger log;
                auto sink = log >> logfile;
                sink << "same ";
                auto other = log >> logfile;
                other << "bytes";
                log.flush();
            }
            gbassert(contents(logfile) == "same bytes");
        }
        fixture.finish();
    }

#if defined(GBWINDOWS)
    std::wstring windows_oracle(const std::wstring& absolute) {
        wchar_t value[1024];
        DWORD length = GetFullPathNameW(absolute.c_str(), 1024, value, nullptr);
        gbassert(length && length < 1024);
        return {value, length};
    }

    GB_TEST(filesystem_path, ordinary_normalization_matches_windows) {
        const fs::path base = LR"(C:\base)";
        for (auto leaf : {LR"(a\..\b)", LR"(a\.\b)", LR"(..\..\b)", L"file.", L"file ",
                          LR"(dir \file)", LR"(dir.\file)", LR"(dir/./child\leaf)"}) {
            auto input = base / leaf;
            gbassert(logical_file_path(leaf, base).native() == windows_oracle(input.native()));
        }
        gbassert(logical_file_path(LR"(dir \file)", base).native() == LR"(C:\base\dir \file)");
        for (const fs::path root : {fs::path(L"C:\\"), fs::path(LR"(\\server\share\)")}) {
            auto joined = root / LR"(..\file)";
            gbassert(logical_file_path(joined, {}).native() == windows_oracle(joined.native()));
            refused([&] { (void)resolve_file_reference(root, LR"(..\file)"); });
        }
    }

    GB_TEST(filesystem_path, extended_aliases_and_confined_references) {
        for (const fs::path base : {fs::path(LR"(C:\base)"), fs::path(LR"(\\server\share\base)")}) {
            auto extended = native_file_path(base);
            gbassert(logical_file_path(extended, {}) == base);
            const auto resolved = resolve_file_reference(extended, LR"(.\blobs\data.bin)");
            gbassert(resolved.lexically_relative(base).generic_u8string() == u8"blobs/data.bin");
            gbassert(native_file_path(logical_file_path(extended, {})) == extended);
            auto logical = base / L"file";
            gbassert(resolve_file_reference(extended, LR"(.\file)") == logical);
            gbassert(logical_file_path(LR"(.\file)", extended) == logical);
            gbassert(resolve_file_reference(base, LR"(junction\..\file)") == logical);
            gbassert(logical_file_path(extended / LR"(dir \file)", {}) == base / LR"(dir \file)");
            for (auto bad : {LR"(.\file)", LR"(a\..\file)", L"file.", LR"(a.\file)"})
                refused([&] { (void)logical_file_path(extended / bad, {}); });
            for (auto bad : {LR"(a\..\..\x)", LR"(C:\x)", L"C:x", LR"(\x)", LR"(\\host\share\x)", LR"(\\.\pipe\x)"})
                refused([&] { (void)resolve_file_reference(base, bad); });
        }
        refused([] { (void)logical_file_path(LR"(\\.\pipe\x)", {}); });
        refused([] { (void)logical_file_path(LR"(\\?\GLOBALROOT\Device\x)", {}); });
        refused([] { (void)logical_file_path(L"C:leaf", L"C:\\base"); });
        refused([] { (void)logical_file_path(L"NUL", L"C:\\base"); });
        refused([] { (void)logical_file_path(L"bad*leaf", L"C:\\base"); });
        refused([] { (void)logical_file_path(std::wstring(L"a\0b", 3), L"C:\\base"); });
        refused([] { (void)logical_file_path(std::wstring(1, wchar_t(0xd800)), L"C:\\base"); });
        logical_path_less less;
        gbassert(!less(L"C:\\Root", L"c:\\root") && !less(L"c:\\root", L"C:\\Root"));
        gbassert(logical_file_path(LR"(C:\Root\File)", {}).native() == LR"(C:\Root\File)");
    }

    GB_TEST(filesystem_path, checked_reader_rejects_joined_extended_dot) {
        try { checked_file_input in(LR"(\\?\C:\base\.\file)"); }
        catch (const file_read_error& e) {
            gbassert(e.detail().operation == file_read_operation::open && !e.detail().native_error);
            return;
        }
        gbassert(false, "joined extended path was admitted");
    }

    GB_TEST(filesystem_path, ordinary_deep_calls_require_adapter) {
        path_fixture f;
        gbassert(f.root.native().size() < 120, "TEMP fixture root must be shorter than 120 UTF-16 units");
        gbassert(!f.root.native().starts_with(L"\\\\?\\") && !f.root.native().starts_with(L"\\\\.\\"),
            "TEMP control requires an ordinary path");
        constexpr auto invalid_evidence = "host or exe is long-path aware; adapter evidence invalid";

        auto dir = f.root / std::wstring(249 - f.root.native().size() - 1, L'd');
        gbassert(dir.native().size() == 249);
        const BOOL created = CreateDirectoryW(dir.c_str(), nullptr);
        const DWORD dir_error = created ? ERROR_SUCCESS : GetLastError();
        std::cout << "ordinary CreateDirectoryW (249 UTF-16 units): Win32 " << dir_error << '\n';
        gbassert(!created, invalid_evidence);
        gbassert(CreateDirectoryW(native_file_path(dir).c_str(), nullptr));

        // Use the directory just created so both spellings address the same existing parent.
        auto create_new = [](const fs::path& file) {
            return CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        };
        for (size_t length : {261u, 320u}) {
            auto file = dir / std::wstring(length - dir.native().size() - 1, L'f');
            gbassert(file.native().size() == length);
            const HANDLE raw = create_new(file);
            const DWORD file_error = raw == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
            unique_win_handle ordinary(raw);
            std::cout << "ordinary CreateFileW (" << length << " UTF-16 units): Win32 " << file_error << '\n';
            gbassert(!ordinary.valid(), invalid_evidence);
            unique_win_handle adapted(create_new(native_file_path(file)));
            gbassert(adapted.valid());
        }
        f.finish();
    }

    GB_TEST(filesystem_path, reserved_device_stems_and_streams_are_refused) {
        const fs::path base = LR"(C:\base)";
        for (auto leaf : {L"NUL.txt", L"com1.json", L"COM\u00b9", L"CON .x", L"PRN.v2chart", L"file:stream"}) {
            const auto input = (base / leaf).native();
            const auto normalized = windows_oracle(input);
            auto utf8 = [](const std::wstring& name) {
                const auto bytes = fs::path(name).u8string();
                return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            };
            std::cout << "GetFullPathNameW(" << utf8(input) << ") = " << utf8(normalized) << '\n';
            refused([&] { (void)logical_file_path(leaf, base); });
        }
    }

    GB_TEST(filesystem_path, directory_leaf_and_component_boundaries) {
        path_fixture f;
        gbassert(f.root.native().size() < 120, "TEMP fixture root must be shorter than 120 UTF-16 units");
        for (size_t length : {247u, 248u, 249u}) {
            auto dir = f.root / std::wstring(length - f.root.native().size() - 1, L'd');
            gbassert(dir.native().size() == length);
            gbassert(fs::create_directory(native_file_path(dir)));
        }
        for (size_t length : {259u, 260u, 261u, 320u}) {
            auto dir = f.root / std::wstring(120, L'a');
            fs::create_directories(native_file_path(dir));
            auto file = dir / std::wstring(length - dir.native().size() - 1, L'f');
            gbassert(file.native().size() == length);
            auto decorated = detail::temp_sibling_path(file);
            gbassert(decorated.native().size() > length && decorated.filename().native().size() <= 255);
            atomic_replace_file(file, "boundary");
            gbassert(contents(file) == "boundary");
        }
        for (size_t units : {254u, 255u, 256u}) {
            auto leaf = std::wstring(units - 2, L'e') + L"\U0001f680";
            auto path = f.root / leaf;
            if (units == 256) refused([&] { (void)native_file_path(path); });
            else gbassert(fs::create_directory(native_file_path(path)));
        }
        // The target fits, but its decorated temp sibling would exceed the component limit.
        const auto limit = f.root / std::wstring(255, L'g');
        bool rejected = false;
        try { atomic_replace_file(limit, "payload"); }
        catch (const file_io_error& e) { rejected = e.data() == std::errc::invalid_argument; }
        gbassert(rejected && !fs::exists(native_file_path(limit)));
        f.finish();
    }

    GB_TEST(filesystem_path, unicode_read_write_and_replace_outcomes) {
        path_fixture f;
        for (bool deep : {false, true}) {
            auto dir = f.directory(deep);
            auto file = dir / "selected.checkpoint.bin";
            auto utf8 = file.generic_u8string();
            const std::string display(reinterpret_cast<const char*>(utf8.data()), utf8.size());
            bool missing = false;
            try { checked_file_input in(file); }
            catch (const file_read_error& e) {
                missing = e.detail().native_error.value() == ERROR_FILE_NOT_FOUND && e.detail().path == file
                    && std::string_view(e.what()).find(display) != std::string_view::npos;
            }
            gbassert(missing);
            atomic_replace_file(file, "old");
            {
                detail::scoped_file_read_fault hook{[&](const fs::path& p, file_read_operation op, std::uint64_t) {
                    if (p == file && op == file_read_operation::read)
                        throw file_read_error{{p, op, {ERROR_READ_FAULT, std::system_category()}}};
                }};
                bool failed = false;
                try { (void)contents(file); }
                catch (const file_read_error& e) {
                    failed = e.detail().native_error.value() == ERROR_READ_FAULT && std::string_view(e.what()).find(display) != std::string_view::npos;
                }
                gbassert(failed);
            }
            const auto native = native_file_path(file);
            const auto native_utf8 = file.u8string();
            const std::string writer_leaf(reinterpret_cast<const char*>(native_utf8.data()), native_utf8.size());
            for (const auto& spelling : {file, native}) {
                detail::replace_faults.temp_flush_error = ERROR_WRITE_FAULT;
                bool flush_refused = false;
                try { atomic_replace_file(spelling, "unflushed"); }
                catch (const file_io_error& e) {
                    flush_refused = e.data().value() == ERROR_WRITE_FAULT &&
                        std::string_view(e.what()).find(writer_leaf + ".") != std::string_view::npos;
                }
                gbassert(flush_refused && contents(file) == "old");
                unique_win_handle reader(CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
                gbassert(reader.valid());
                bool pre = false;
                try { atomic_replace_file(spelling, "blocked"); }
                catch (const file_io_error& e) {
                    pre = e.data().value() == ERROR_SHARING_VIOLATION && std::string_view(e.what()).find(writer_leaf) != std::string_view::npos;
                }
                gbassert(pre && contents(file) == "old");
                detail::replace_faults.target_identity_error = ERROR_ACCESS_DENIED;
                bool unknown = false;
                try { atomic_replace_file(spelling, "unknown"); }
                catch (const replace_outcome_unknown_error& e) {
                    unknown = e.data().value() == ERROR_ACCESS_DENIED && std::string_view(e.what()).find(writer_leaf) != std::string_view::npos;
                }
                gbassert(unknown && contents(file) == "old");
                reader.reset(CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
                gbassert(reader.valid());
                detail::replace_faults.commit_flush_error = ERROR_IO_DEVICE;
                bool committed = false;
                try { atomic_replace_file(spelling, "committed"); }
                catch (const replace_not_durable_error& e) {
                    committed = e.data().value() == ERROR_IO_DEVICE && std::string_view(e.what()).find(writer_leaf) != std::string_view::npos;
                }
                gbassert(committed && contents(file) == "committed");
                reader.reset();
                atomic_replace_file(spelling, "old");
                for (const auto& entry : fs::directory_iterator(native_file_path(dir)))
                    gbassert(entry.path().filename() == file.filename());
            }
        }
        f.finish();
    }

    // Mount-point reparse data: tag, byte count, reserved, substitute and display name ranges.
    DWORD make_junction(const fs::path& directory, const fs::path& target) {
        auto native = native_file_path(directory);
        unique_win_handle h(CreateFileW(native.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!h.valid()) return GetLastError();
        const auto substitute = L"\\??\\" + target.native();
        const auto sub_bytes = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
        const auto print_bytes = static_cast<WORD>(target.native().size() * sizeof(wchar_t));
        const WORD print_offset = static_cast<WORD>(sub_bytes + sizeof(wchar_t));
        const WORD data_bytes = static_cast<WORD>(8 + print_offset + print_bytes + sizeof(wchar_t));
        std::vector<std::byte> data(8u + data_bytes);
        const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
        const WORD header[]{data_bytes, 0, 0, sub_bytes, print_offset, print_bytes};
        std::memcpy(data.data(), &tag, sizeof(tag));
        std::memcpy(data.data() + 4, header, sizeof(header));
        std::memcpy(data.data() + 16, substitute.c_str(), sub_bytes);
        std::memcpy(data.data() + 16 + print_offset, target.c_str(), print_bytes);
        DWORD returned{};
        return DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, data.data(), static_cast<DWORD>(data.size()),
            nullptr, 0, &returned, nullptr) ? ERROR_SUCCESS : GetLastError();
    }

    GB_TEST(filesystem_path, junction_parent_opens_base_file_short_and_deep) {
        path_fixture f;
        auto target = f.root / "elsewhere" / "target";
        fs::create_directories(native_file_path(target));
        atomic_replace_file(target.parent_path() / "file", "wrong parent");
        for (bool deep : {false, true}) {
            auto base = f.directory(deep);
            auto junction = base / "junction";
            gbassert(fs::create_directory(native_file_path(junction)));
            const auto error = make_junction(junction, target);
            if (error == ERROR_PRIVILEGE_NOT_HELD || error == ERROR_ACCESS_DENIED ||
                error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION) {
                std::cout << "UNAVAILABLE junction test (" << (deep ? "deep" : "short") << "): Win32 " << error << '\n';
                f.finish();
                return;
            }
            gbassert(error == ERROR_SUCCESS);
            atomic_replace_file(target / "sentinel", "junction target");
            gbassert(contents(junction / "sentinel") == "junction target");
            atomic_replace_file(base / "file", "base");
            gbassert(contents(junction / ".." / "file") == "base");
            gbassert(fs::remove(native_file_path(junction)));
        }
        f.finish();
    }
#else
    GB_TEST(filesystem_path, posix_parent_and_key_semantics) {
        gbassert(logical_file_path("a/../b", "/root").native() == "/root/a/../b");
        gbassert(native_file_path("/root/a/../b").native() == "/root/a/../b");
        refused([] { (void)resolve_file_reference("/root", "a/../b"); });
        gbassert(resolve_file_reference("/root", "dir/file") == "/root/dir/file");
        gbassert(logical_path_less{}("/A", "/a"));
    }
#endif
}
