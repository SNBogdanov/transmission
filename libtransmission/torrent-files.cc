// This file Copyright © Mnemosyne LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosyne LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::find()
#include <array>
#include <cstddef>
#include <cctype>
#include <functional>
#include <iterator>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <small/map.hpp>

#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"

using namespace std::literals;

namespace
{

using file_func_t = std::function<void(std::string_view filename)>;

[[nodiscard]] bool is_folder(std::string_view const path)
{
    auto const info = tr_sys_path_get_info(path);
    return info && info->isFolder();
}

[[nodiscard]] bool is_empty_folder(std::string_view const path)
{
    if (!is_folder(path))
    {
        return false;
    }

    if (auto const odir = tr_sys_dir_open(path); odir != TR_BAD_SYS_DIR)
    {
        char const* name_cstr = nullptr;
        while ((name_cstr = tr_sys_dir_read_name(odir)) != nullptr)
        {
            auto const name = std::string_view{ name_cstr };
            if (name != "." && name != "..")
            {
                tr_sys_dir_close(odir);
                return false;
            }
        }
        tr_sys_dir_close(odir);
    }

    return true;
}

void depth_first_walk(std::string_view const path, file_func_t const& func, std::optional<int> max_depth = {})
{
    if (is_folder(path) && (!max_depth || *max_depth > 0))
    {
        if (auto const odir = tr_sys_dir_open(path); odir != TR_BAD_SYS_DIR)
        {
            char const* name_cstr = nullptr;
            while ((name_cstr = tr_sys_dir_read_name(odir)) != nullptr)
            {
                auto const name = std::string_view{ name_cstr };
                if (name == "." || name == "..")
                {
                    continue;
                }

                depth_first_walk(tr_pathbuf{ path, '/', name }, func, max_depth ? *max_depth - 1 : max_depth);
            }

            tr_sys_dir_close(odir);
        }
    }

    func(path);
}

void remove_temp_dir(std::string_view const path)
{
    // Remove the whole temp tree bottom-up, including files that a custom
    // remove callback may have refused to delete. This is only used for the
    // internal <torrent>__XXXXXX staging directory.
    depth_first_walk(path, [](std::string_view const filename) { tr_sys_path_remove(filename); });
}

void remove_stale_temp_dirs(std::string_view const parent, std::string_view const prefix)
{
    auto const odir = tr_sys_dir_open(parent);
    if (odir == TR_BAD_SYS_DIR)
    {
        return;
    }

    auto const prefix_with_sep = fmt::format("{}__", prefix);
    auto stale = std::vector<tr_pathbuf>{};

    char const* name_cstr = nullptr;
    while ((name_cstr = tr_sys_dir_read_name(odir)) != nullptr)
    {
        auto const name = std::string_view{ name_cstr };
        if (name.size() == prefix_with_sep.size() + 6 && name.starts_with(prefix_with_sep))
        {
            stale.emplace_back(parent, '/', name);
        }
    }

    tr_sys_dir_close(odir);

    for (auto const& path : stale)
    {
        remove_temp_dir(path.sv());
    }
}

bool is_junk_file(std::string_view filename)
{
    auto const base = tr_sys_path_basename(filename);

#ifdef __APPLE__
    // check for resource forks. <http://web.archive.org/web/20101010051608/http://support.apple.com/kb/TA20578>
    if (tr_strv_starts_with(base, "._"sv))
    {
        return true;
    }
#endif

    auto constexpr Files = std::array<std::string_view, 3>{
        ".DS_Store"sv,
        "Thumbs.db"sv,
        "desktop.ini"sv,
    };

    return std::ranges::find(Files, base) != std::ranges::end(Files);
}

} // unnamed namespace

// ---

std::optional<tr_torrent_files::FoundFile> tr_torrent_files::find(
    tr_file_index_t file_index,
    std::string_view const* paths,
    size_t n_paths) const
{
    auto filename = tr_pathbuf{};
    auto const& subpath = path(file_index);

    for (size_t path_idx = 0; path_idx < n_paths; ++path_idx)
    {
        auto const base = paths[path_idx];

        filename.assign(base, '/', subpath);
        if (auto const info = tr_sys_path_get_info(filename); info)
        {
            return FoundFile{ *info, std::move(filename), std::size(base) };
        }

        filename.assign(base, '/', subpath, PartialFileSuffix);
        if (auto const info = tr_sys_path_get_info(filename); info)
        {
            return FoundFile{ *info, std::move(filename), std::size(base) };
        }
    }

    return {};
}

bool tr_torrent_files::has_any_local_data(std::string_view const* paths, size_t n_paths) const
{
    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (find(i, paths, n_paths))
        {
            return true;
        }
    }

    return false;
}

std::string_view tr_torrent_files::primary_mime_type() const
{
    // count up how many bytes there are for each mime-type in the torrent
    auto size_per_mime_type = small::unordered_map<std::string_view, size_t, 256U>{};
    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        auto const mime_type = tr_get_mime_type_for_filename(path(i));
        size_per_mime_type[mime_type] += file_size(i);
    }

    if (std::empty(size_per_mime_type))
    {
        // https://developer.mozilla.org/en-US/docs/Web/HTTP/Basics_of_HTTP/MIME_types/Common_types
        // application/octet-stream is the default value for all other cases.
        // An unknown file type should use this type.
        auto constexpr Fallback = "application/octet-stream"sv;
        return Fallback;
    }

    auto const it = std::ranges::max_element(
        size_per_mime_type,
        [](auto const& a, auto const& b) { return a.second < b.second; });
    return it->first;
}

// ---

bool tr_torrent_files::move(
    std::string_view old_parent_in,
    std::string_view parent_in,
    std::string_view parent_name,
    tr_error* error,
    bool move_partial_files,
    bool torrent_is_done,
    bool rename_partial_files,
    std::function<bool(tr_file_index_t)> const& is_file_wanted) const
{
    auto const old_parent = tr_pathbuf{ old_parent_in };
    auto const parent = tr_pathbuf{ parent_in };
    tr_logAddTrace(fmt::format("Moving files from '{:s}' to '{:s}'", old_parent, parent), parent_name);

    if (tr_sys_path_is_same(old_parent, parent) && !(torrent_is_done && rename_partial_files))
    {
        return true;
    }

    // A completed torrent must have every wanted file either in the source
    // or already at the destination. Do this before moving anything so a
    // missing file cannot cause a partial move followed by cleanup of the
    // source directories.
    if (torrent_is_done)
    {
        auto const source_and_target = std::array<std::string_view, 2>{ old_parent.sv(), parent.sv() };
        for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
        {
            if (file_size(i) == 0U || (is_file_wanted && !is_file_wanted(i)))
            {
                continue;
            }

            if (!find(i, std::data(source_and_target), std::size(source_and_target)))
            {
                if (error != nullptr)
                {
                    error->set(ENOENT, fmt::format("Missing wanted file '{}'", path(i)));
                }
                return false;
            }
        }
    }

    if (!tr_sys_dir_create(parent, TR_SYS_DIR_CREATE_PARENTS, 0777, error))
    {
        return false;
    }

    auto const paths = std::array<std::string_view, 1>{ old_parent.sv() };

    auto err = bool{};

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        auto const found = find(i, std::data(paths), std::size(paths));
        if (!found)
        {
            continue;
        }

        auto const is_partial = tr_strv_ends_with(found->filename().sv(), PartialFileSuffix);

        /* Keep .part files in the source directory when partial-file moves
         * are disabled: they are still needed for seeding and copying them
         * to a different filesystem allocates the full file size there.
         * A completed torrent never takes partial files along, except a wanted
         * file that is renamed in place and moved as a completed file.
         * Unwanted files are never that exception: their .part files can be
         * preallocated full-size but still contain almost no data. */
        auto const is_wanted = !is_file_wanted || is_file_wanted(i);

        /* A completion move takes only the wanted files: everything else is
         * data the torrent no longer needs, whether it is complete or not. */
        if (torrent_is_done && !is_wanted)
        {
            continue;
        }

        auto const partial_can_move = torrent_is_done ? (rename_partial_files && is_wanted) : move_partial_files;
        if (is_partial && !partial_can_move)
        {
            continue;
        }

        auto old_path = std::string{ found->filename().sv() };
        auto const path = tr_pathbuf{ parent, '/', found->subpath() };

        if (is_partial && torrent_is_done)
        {
            auto const renamed_path = tr_pathbuf{ old_parent, '/', found->subpath() };
            if (!tr_sys_path_is_same(old_path, renamed_path.sv()) && !tr_file_move(old_path, renamed_path, false, error))
            {
                err = true;
                break;
            }
            old_path = std::string{ renamed_path.sv() };
        }

        tr_logAddTrace(fmt::format("Found file #{:d} '{:s}'", i, old_path), parent_name);

        if (tr_sys_path_is_same(old_path, path))
        {
            continue;
        }

        tr_logAddTrace(fmt::format("Moving file #{:d} to '{:s}'", i, old_path, path), parent_name);
        if (!tr_file_move(old_path, path, true, error))
        {
            err = true;
            break;
        }
    }

    // After moving the files, drop the directories that are now empty. Do not
    // call tr_torrent_files::remove() here: that is the "delete local data"
    // path, which moves every torrent file it finds into a temp dir and deletes
    // it there -- including the files that a move deliberately left behind
    // (e.g. partial '.part' files when partial-file moves are disabled).
    if (!err)
    {
        depth_first_walk(
            old_parent,
            [](std::string_view const path)
            {
                if (!is_empty_folder(path))
                {
                    return;
                }

                // Since the files have already been moved, errors in this step
                // are considered secondary and aren't propagated back in `err`.
                // Log them instead.
                if (auto log_error = tr_error{}; !tr_sys_path_remove(path, &log_error))
                {
                    tr_logAddWarn(
                        fmt::format(
                            fmt::runtime(_("Couldn't remove '{path}': {error} ({error_code})")),
                            fmt::arg("path", path),
                            fmt::arg("error", log_error.message()),
                            fmt::arg("error_code", log_error.code())));
                }
            });
    }

    return !err;
}

// ---

/**
 * This convoluted code does something (seemingly) simple:
 * remove the torrent's local files.
 *
 * Fun complications:
 * 1. Try to preserve the directory hierarchy in the recycle bin.
 * 2. If there are nontorrent files, don't delete them...
 * 3. ...unless the other files are "junk", such as .DS_Store
 */
void tr_torrent_files::remove(
    std::string_view parent_in,
    std::string_view tmpdir_prefix,
    tr_torrent_remove_func const& func,
    tr_error* error) const
{
    auto const parent = tr_pathbuf{ parent_in };

    // don't try to delete local data if the directory's gone missing
    if (!tr_sys_path_exists(parent))
    {
        return;
    }

    // Remove staging directories left behind by an interrupted removal
    // before creating a new one for this attempt.
    remove_stale_temp_dirs(parent.sv(), tmpdir_prefix);

    // try to make a tmpdir
    auto tmpdir = tr_pathbuf{ parent, '/', tmpdir_prefix, "__XXXXXX"sv };
    if (!tr_sys_dir_create_temp(std::data(tmpdir), error))
    {
        return;
    }

    // move the local data to the tmpdir
    auto const paths = std::array<std::string_view, 1>{ parent.sv() };
    for (tr_file_index_t idx = 0, n_files = file_count(); idx < n_files; ++idx)
    {
        if (auto const found = find(idx, std::data(paths), std::size(paths)); found)
        {
            // if moving a file fails, give up and let the error propagate
            if (!tr_file_move(found->filename(), tr_pathbuf{ tmpdir, '/', found->subpath() }, false, error))
            {
                remove_temp_dir(tmpdir.sv());
                return;
            }
        }
    }

    // Make a list of the top-level torrent files & folders
    // because we'll need it below in the 'remove junk' phase
    auto const path = tr_pathbuf{ parent, '/', tmpdir_prefix };
    auto top_files = std::set<std::string>{ std::string{ path } };
    depth_first_walk(
        tmpdir,
        [&parent, &tmpdir, &top_files](std::string_view const filename)
        {
            if (tmpdir != filename)
            {
                top_files.emplace(tr_pathbuf{ parent, '/', tr_sys_path_basename(filename) });
            }
        },
        1);

    auto const func_wrapper = [&error, &func, &tmpdir](std::string_view const filename)
    {
        if (tmpdir != filename)
        {
            func(filename, error);
        }
    };

    // Remove the tmpdir.
    // Since `func` might send files to a recycle bin, try to preserve
    // the folder hierarchy by removing top-level files & folders first.
    // But that can fail -- e.g. `func` might refuse to remove nonempty
    // directories -- so plan B is to remove everything bottom-up.
    depth_first_walk(tmpdir, func_wrapper, 1);
    depth_first_walk(tmpdir, func_wrapper);
    remove_temp_dir(tmpdir.sv());

    // OK we've removed the local data.
    // What's left are empty folders, junk, and user-generated files.
    // Remove the first two categories and leave the third alone.
    auto const remove_junk = [](std::string_view const filename)
    {
        if (is_empty_folder(filename) || is_junk_file(filename))
        {
            tr_sys_path_remove(filename);
        }
    };
    for (auto const& filename : top_files)
    {
        depth_first_walk(filename, remove_junk);
    }
}

namespace
{

// `is_unix_reserved_file` and `is_win32_reserved_file` kept as `maybe_unused`
// for potential support of different filesystems on the same OS
[[nodiscard, maybe_unused]] bool is_unix_reserved_file(std::string_view in) noexcept
{
    static auto constexpr ReservedNames = std::array<std::string_view, 2>{
        "."sv,
        ".."sv,
    };
    return (std::ranges::find(ReservedNames, in) != std::ranges::end(ReservedNames));
}

// https://docs.microsoft.com/en-us/windows/win32/fileio/naming-a-file
// Do not use the following reserved names for the name of a file:
// CON, PRN, AUX, NUL, COM1, COM2, COM3, COM4, COM5, COM6, COM7, COM8,
// COM9, LPT1, LPT2, LPT3, LPT4, LPT5, LPT6, LPT7, LPT8, and LPT9.
// Also avoid these names followed immediately by an extension;
// for example, NUL.txt is not recommended.
[[nodiscard, maybe_unused]] bool is_win32_reserved_file(std::string_view in) noexcept
{
    if (std::empty(in))
    {
        return false;
    }

    // Shortcut to avoid extra work below.
    // All the paths below involve filenames that begin with one of these chars
    static auto constexpr ReservedFilesBeginWithOneOf = "ACLNP"sv;
    if (ReservedFilesBeginWithOneOf.find(static_cast<char>(toupper(in.front()))) == std::string_view::npos)
    {
        return false;
    }

    auto in_upper = tr_pathbuf{ in };
    std::ranges::for_each(in_upper, [](auto& ch) { ch = static_cast<char>(toupper(ch)); });
    auto const in_upper_sv = in_upper.sv();

    static auto constexpr ReservedNames = std::array<std::string_view, 22>{
        "AUX"sv,  "CON"sv,  "NUL"sv,  "PRN"sv, //
        "COM1"sv, "COM2"sv, "COM3"sv, "COM4"sv, "COM5"sv, "COM6"sv, "COM7"sv, "COM8"sv, "COM9"sv, //
        "LPT1"sv, "LPT2"sv, "LPT3"sv, "LPT4"sv, "LPT5"sv, "LPT6"sv, "LPT7"sv, "LPT8"sv, "LPT9"sv, //
    };
    if (std::ranges::find(ReservedNames, in_upper_sv) != std::ranges::end(ReservedNames))
    {
        return true;
    }

    static auto constexpr ReservedPrefixes = std::array<std::string_view, 22>{
        "AUX."sv,  "CON."sv,  "NUL."sv,  "PRN."sv, //
        "COM1."sv, "COM2."sv, "COM3."sv, "COM4."sv, "COM5."sv, "COM6."sv, "COM7."sv, "COM8."sv, "COM9."sv, //
        "LPT1."sv, "LPT2."sv, "LPT3."sv, "LPT4."sv, "LPT5."sv, "LPT6."sv, "LPT7."sv, "LPT8."sv, "LPT9."sv, //
    };
    return std::ranges::any_of(
        ReservedPrefixes,
        [in_upper_sv](auto const& prefix) { return tr_strv_starts_with(in_upper_sv, prefix); });
}

[[nodiscard]] bool is_reserved_file(std::string_view in, bool os_specific) noexcept
{
    if (!os_specific)
    {
        return is_unix_reserved_file(in) || is_win32_reserved_file(in);
    }
#ifdef _WIN32
    return is_win32_reserved_file(in);
#else
    return is_unix_reserved_file(in);
#endif
}

// `is_unix_reserved_char` and `is_win32_reserved_char` kept as `maybe_unused`
// for potential support of different filesystems on the same OS
[[nodiscard, maybe_unused]] auto constexpr is_unix_reserved_char([[maybe_unused]] unsigned char ch) noexcept
{
    // TODO: keep this here for future uses
    return false;
}

// https://docs.microsoft.com/en-us/windows/desktop/FileIO/naming-a-file
// Use any character in the current code page for a name, including Unicode
// characters and characters in the extended character set (128–255),
// except for the following:
[[nodiscard, maybe_unused]] auto constexpr is_win32_reserved_char(unsigned char ch) noexcept
{
    switch (ch)
    {
    case '"':
    case '*':
    case ':':
    case '<':
    case '>':
    case '?':
    case '\\':
    case '|':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] auto constexpr is_reserved_char(unsigned char ch, bool os_specific) noexcept
{
    if (ch <= 31 || ch == '/')
    {
        return true;
    }

    if (!os_specific)
    {
        return is_unix_reserved_char(ch) || is_win32_reserved_char(ch);
    }
#ifdef _WIN32
    return is_win32_reserved_char(ch);
#else
    return is_unix_reserved_char(ch);
#endif
}

// https://en.wikipedia.org/wiki/Filename#Comparison_of_filename_limitations
void append_sanitized_component(std::string_view in, tr_pathbuf& out, bool os_specific)
{
#ifdef _WIN32
    // remove leading and trailing spaces
    in = tr_strv_strip(in);

    // remove trailing periods
    while (tr_strv_ends_with(in, '.'))
    {
        in.remove_suffix(1);
    }
#endif

    // replace reserved filenames with an underscore
    if (is_reserved_file(in, os_specific))
    {
        out.append('_');
    }

    // replace reserved characters with an underscore
    auto const add_char = [os_specific](auto ch)
    {
        return is_reserved_char(ch, os_specific) ? '_' : ch;
    };
    std::ranges::transform(in, std::back_inserter(out), add_char);
}

} // namespace

void tr_torrent_files::sanitize_subpath(std::string_view path, tr_pathbuf& append_me, bool os_specific)
{
    auto segment = std::string_view{};
    while (tr_strv_sep(&path, &segment, '/'))
    {
        append_sanitized_component(segment, append_me, os_specific);
        append_me.append('/');
    }

    if (auto const n = std::size(append_me); n > 0)
    {
        append_me.resize(n - 1); // remove trailing slash
    }
}
