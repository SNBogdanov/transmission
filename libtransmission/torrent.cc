// This file Copyright © Mnemosyne LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosyne LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno> // EINVAL
#include <chrono>
#include <cstddef> // size_t
#include <ctime>
#include <map>
#include <sstream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>

#include "libtransmission/transmission.h"

#include "libtransmission/announcer.h"
#include "libtransmission/bandwidth.h"
#include "libtransmission/completion.h"
#include "libtransmission/crypto-utils.h" // for tr_sha1()
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/file.h"
#include "libtransmission/inout.h" // tr_ioTestPiece()
#include "libtransmission/local-data.h"
#include "libtransmission/log.h"
#include "libtransmission/magnet-metainfo.h"
#include "libtransmission/peer-common.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/resume.h"
#include "libtransmission/session.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/subprocess.h"
#include "libtransmission/torrent-ctor.h"
#include "libtransmission/torrent-magnet.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/torrent.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"
#include "libtransmission/version.h"
#include "libtransmission/web-utils.h"

struct tr_ctor;

using namespace std::literals;
using namespace tr::Values;

#define tr_return_if_fail(expr) \
    do \
    { \
        if (expr) [[likely]] \
        { \
        } \
        else \
        { \
            tr_logAddWarn(#expr); \
            return; \
        } \
    } while (0)
#define tr_return_val_if_fail(expr, val) \
    do \
    { \
        if (expr) [[likely]] \
        { \
        } \
        else \
        { \
            tr_logAddWarn(#expr); \
            return val; \
        } \
    } while (0)

namespace
{

int compare_file_paths(std::string_view lhs, std::string_view rhs) noexcept
{
    auto const n = std::min(std::size(lhs), std::size(rhs));

    for (size_t i = 0; i < n; ++i)
    {
        auto const l = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(lhs[i])));
        auto const r = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(rhs[i])));

        if (l != r)
        {
            return l < r ? -1 : 1;
        }
    }

    if (std::size(lhs) == std::size(rhs))
    {
        return 0;
    }

    return std::size(lhs) < std::size(rhs) ? -1 : 1;
}

} // namespace

// ---

void tr_torrent::Error::set_tracker_warning(tr_interned_string announce_url, std::string_view errmsg)
{
    announce_url_ = announce_url;
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::TrackerWarning;
}

void tr_torrent::Error::set_tracker_error(tr_interned_string announce_url, std::string_view errmsg)
{
    announce_url_ = announce_url;
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::TrackerError;
}

void tr_torrent::Error::set_local_error(std::string_view errmsg)
{
    announce_url_.clear();
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::LocalError;
}

void tr_torrent::Error::clear() noexcept
{
    announce_url_.clear();
    errmsg_.clear();
    error_type_ = tr_stat::Error::Ok;
}

void tr_torrent::Error::clear_if_tracker() noexcept
{
    if (is_tracker())
    {
        clear();
    }
}

// ---

std::string tr_torrentName(tr_torrent const* tor)
{
    return tor != nullptr ? tor->name() : ""s;
}

tr_torrent_id_t tr_torrentId(tr_torrent const* tor)
{
    return tor != nullptr ? tor->id() : -1;
}

tr_torrent* tr_torrentFindFromId(tr_session* session, tr_torrent_id_t id)
{
    return session != nullptr ? session->torrents().get(id) : nullptr;
}

tr_torrent* tr_torrentFindFromMetainfo(tr_session* session, tr_torrent_metainfo const* metainfo)
{
    if (session == nullptr || metainfo == nullptr)
    {
        return nullptr;
    }

    return session->torrents().get(metainfo->info_hash());
}

tr_torrent* tr_torrentFindFromMagnetLink(tr_session* session, std::string_view const magnet_link)
{
    return session->torrents().get(magnet_link);
}

bool tr_torrentSetMetainfoFromFile(tr_torrent* tor, tr_torrent_metainfo const* metainfo, char const* filename)
{
    if (tr_torrentHasMetadata(tor))
    {
        return false;
    }

    auto error = tr_error{};
    tor->use_metainfo_from_file(metainfo, filename, &error);
    if (error)
    {
        tor->error().set_local_error(
            fmt::format(
                fmt::runtime(_("Couldn't use metainfo from '{path}' for '{magnet}': {error} ({error_code})")),
                fmt::arg("path", filename),
                fmt::arg("magnet", tor->magnet()),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return false;
    }

    return true;
}

// ---

namespace
{
bool did_files_disappear(tr_torrent* tor, std::optional<bool> has_any_local_data = {})
{
    auto const has = has_any_local_data ? *has_any_local_data : tor->has_any_local_data();
    return tor->has_total() > 0 && !has;
}

bool set_local_error_if_files_disappeared(tr_torrent* tor, std::optional<bool> has_any_local_data = {})
{
    auto const files_disappeared = did_files_disappear(tor, has_any_local_data);

    if (files_disappeared)
    {
        tr_logAddTraceTor(tor, "[LAZY] uh oh, the files disappeared");
        tor->error().set_local_error(
            _("No data found! Ensure your drives are connected or use \"Set Location\". "
              "To re-download, use \"Verify Local Data\" and start the torrent afterwards."));
    }

    return files_disappeared;
}

/* returns true if the seed ratio applies --
 * it applies if the torrent's a seed AND it has a seed ratio set */
bool tr_torrentGetSeedRatioBytes(tr_torrent const* tor, uint64_t* setme_left, uint64_t* setme_goal)
{
    bool seed_ratio_applies = false;

    TR_ASSERT(tr_isTorrent(tor));

    if (auto const seed_ratio = tor->effective_seed_ratio(); seed_ratio)
    {
        auto const uploaded = tor->bytes_uploaded_.ever();
        auto const baseline = tor->size_when_done();
        auto const goal = static_cast<uint64_t>(static_cast<double>(baseline) * *seed_ratio);

        if (setme_left != nullptr)
        {
            *setme_left = goal > uploaded ? goal - uploaded : 0;
        }

        if (setme_goal != nullptr)
        {
            *setme_goal = goal;
        }

        seed_ratio_applies = tor->is_done();
    }

    return seed_ratio_applies;
}

bool tr_torrentIsSeedRatioDone(tr_torrent const* tor)
{
    auto bytes_left = uint64_t{};
    return tr_torrentGetSeedRatioBytes(tor, &bytes_left, nullptr) && bytes_left == 0;
}
} // namespace

// --- PER-TORRENT UL / DL SPEEDS

void tr_torrentSetSpeedLimit_KBps(tr_torrent* const tor, tr_direction const dir, size_t const limit_kbyps)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_speed_limit(dir, Speed{ limit_kbyps, Speed::Units::KByps });
}

size_t tr_torrentGetSpeedLimit_KBps(tr_torrent const* const tor, tr_direction const dir)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return static_cast<size_t>(tor->speed_limit(dir).count(Speed::Units::KByps));
}

void tr_torrentUseSpeedLimit(tr_torrent* const tor, tr_direction const dir, bool const enabled)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->use_speed_limit(dir, enabled);
}

bool tr_torrentUsesSpeedLimit(tr_torrent const* const tor, tr_direction const dir)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->uses_speed_limit(dir);
}

void tr_torrentUseSessionLimits(tr_torrent* const tor, bool const enabled)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (tor->bandwidth().honor_parent_limits(tr_direction::Up, enabled) ||
        tor->bandwidth().honor_parent_limits(tr_direction::Down, enabled))
    {
        tor->set_dirty();
    }
}

bool tr_torrentUsesSessionLimits(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->uses_session_limits();
}

// --- Download Ratio

void tr_torrentSetRatioMode(tr_torrent* const tor, tr_ratiolimit mode)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_seed_ratio_mode(mode);
}

tr_ratiolimit tr_torrentGetRatioMode(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->seed_ratio_mode();
}

void tr_torrentSetRatioLimit(tr_torrent* const tor, double desired_ratio)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_seed_ratio(desired_ratio);
}

double tr_torrentGetRatioLimit(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->seed_ratio();
}

bool tr_torrentGetSeedRatio(tr_torrent const* const tor, double* ratio)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const val = tor->effective_seed_ratio();

    if (ratio != nullptr && val)
    {
        *ratio = *val;
    }

    return val.has_value();
}

// ---

void tr_torrentSetIdleMode(tr_torrent* const tor, tr_idlelimit mode)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_idle_limit_mode(mode);
}

tr_idlelimit tr_torrentGetIdleMode(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->idle_limit_mode();
}

void tr_torrentSetIdleLimit(tr_torrent* const tor, uint16_t idle_minutes)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_idle_limit_minutes(idle_minutes);
}

uint16_t tr_torrentGetIdleLimit(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->idle_limit_minutes();
}

namespace
{
namespace script_helpers
{
[[nodiscard]] std::string build_labels_string(tr_torrent::labels_t const& labels)
{
    auto buf = std::stringstream{};

    for (auto it = std::begin(labels), end = std::end(labels); it != end;)
    {
        buf << it->sv();

        if (++it != end)
        {
            buf << ',';
        }
    }

    return buf.str();
}

[[nodiscard]] std::string buildTrackersString(tr_torrent const* tor)
{
    auto buf = std::stringstream{};

    for (size_t i = 0, n = tr_torrentTrackerCount(tor); i < n; ++i)
    {
        buf << tr_torrentTracker(tor, i).host_and_port;

        if (i < n)
        {
            buf << ',';
        }
    }

    return buf.str();
}

constexpr bool is_space(char const ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

constexpr bool is_quote(char const ch) noexcept
{
#ifdef _WIN32
    return ch == '"';
#else
    return ch == '"' || ch == '\'';
#endif
}

constexpr bool is_env_name_char(char const ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}

[[nodiscard]] std::string expand_env_vars(std::string_view const str, std::map<std::string_view, std::string_view> const& env)
{
    auto expanded = std::string{};
    expanded.reserve(std::size(str));

    for (size_t i = 0, n = std::size(str); i < n;)
    {
        if (str[i] == '%')
        {
            if (auto const close = str.find('%', i + 1); close != std::string_view::npos)
            {
                auto const name = str.substr(i + 1, close - i - 1);
                if (auto const it = env.find(name); it != std::end(env))
                {
                    expanded += it->second;
                    i = close + 1;
                    continue;
                }
            }
        }
        else if (str[i] == '$')
        {
            auto name_begin = i + 1;
            auto name_end = name_begin;
            auto next = name_begin;

            if (name_begin < n && str[name_begin] == '{')
            {
                ++name_begin;
                name_end = str.find('}', name_begin);
                next = name_end == std::string_view::npos ? name_begin : name_end + 1;
            }
            else
            {
                while (name_end < n && is_env_name_char(str[name_end]))
                {
                    ++name_end;
                }

                next = name_end;
            }

            if (name_end != std::string_view::npos && name_end > name_begin)
            {
                auto const name = str.substr(name_begin, name_end - name_begin);
                if (auto const it = env.find(name); it != std::end(env))
                {
                    expanded += it->second;
                    i = next;
                    continue;
                }
            }
        }

        expanded += str[i++];
    }

    return expanded;
}

[[nodiscard]] std::vector<std::string> split_command_line(std::string_view const command_line)
{
    auto const trimmed = tr_strv_strip(command_line);
    if (std::empty(trimmed))
    {
        return {};
    }

    auto argv = std::vector<std::string>{};
    auto arg = std::string{};
    auto in_arg = false;
    auto quote = '\0';

    for (size_t i = 0, n = std::size(trimmed); i < n; ++i)
    {
        auto const ch = trimmed[i];

        if (quote != '\0')
        {
            if (ch == quote)
            {
                quote = '\0';
            }
#ifndef _WIN32
            else if (ch == '\\' && quote == '"' && i + 1 < n)
            {
                arg += trimmed[++i];
            }
#endif
            else
            {
                arg += ch;
            }

            continue;
        }

        if (is_space(ch))
        {
            if (in_arg)
            {
                argv.emplace_back(std::move(arg));
                arg.clear();
                in_arg = false;
            }

            continue;
        }

        if (is_quote(ch))
        {
            quote = ch;
            in_arg = true;
        }
#ifndef _WIN32
        else if (ch == '\\' && i + 1 < n)
        {
            arg += trimmed[++i];
            in_arg = true;
        }
#endif
        else
        {
            arg += ch;
            in_arg = true;
        }
    }

    if (in_arg)
    {
        argv.emplace_back(std::move(arg));
    }

    return argv;
}

[[nodiscard]] std::vector<std::string> build_script_argv(
    std::string_view const script,
    std::map<std::string_view, std::string_view> const& env)
{
    auto argv = split_command_line(script);

    for (auto& arg : argv)
    {
        arg = expand_env_vars(arg, env);
    }

    return argv;
}

bool torrentCallScript(tr_torrent const* tor, std::string const& script, tr_spawn_callback on_exit)
{
    if (std::empty(script))
    {
        return false;
    }

    auto const now = tr_time();

    auto torrent_dir = tr_pathbuf{ tor->current_dir() };
    tr_sys_path_native_separators(std::data(torrent_dir));

    auto const id_str = std::to_string(tr_torrentId(tor));
    auto const labels_str = build_labels_string(tor->labels());
    auto const trackers_str = buildTrackersString(tor);
    auto const bytes_downloaded_str = std::to_string(tor->bytes_downloaded_.ever());
    auto const localtime_str = fmt::format("{:%a %b %d %T %Y%n}", *std::localtime(&now));
    auto const priority_str = std::to_string(tor->get_priority());

    auto const env = std::map<std::string_view, std::string_view>{
        { "TR_APP_VERSION"sv, SHORT_VERSION_STRING },
        { "TR_TIME_LOCALTIME"sv, localtime_str },
        { "TR_TORRENT_BYTES_DOWNLOADED"sv, bytes_downloaded_str },
        { "TR_TORRENT_DIR"sv, torrent_dir.c_str() },
        { "TR_TORRENT_HASH"sv, tor->info_hash_string() },
        { "TR_TORRENT_ID"sv, id_str },
        { "TR_TORRENT_LABELS"sv, labels_str },
        { "TR_TORRENT_NAME"sv, tor->name() },
        { "TR_TORRENT_PRIORITY"sv, priority_str },
        { "TR_TORRENT_TRACKERS"sv, trackers_str },
    };

    auto const script_argv = build_script_argv(script, env);
    if (std::empty(script_argv))
    {
        return false;
    }

    auto cmd = std::vector<char const*>{};
    cmd.reserve(std::size(script_argv) + 1);
    for (auto const& arg : script_argv)
    {
        cmd.push_back(arg.c_str());
    }
    cmd.push_back(nullptr);

    tr_logAddInfoTor(tor, fmt::format(fmt::runtime(_("Calling script '{path}'")), fmt::arg("path", script)));

    auto error = tr_error{};
    if (!tr_spawn_async(std::data(cmd), env, TR_IF_WIN32("\\", "/"), &error, std::move(on_exit)))
    {
        tr_logAddWarnTor(
            tor,
            fmt::format(
                fmt::runtime(_("Couldn't call script '{path}': {error} ({error_code})")),
                fmt::arg("path", script),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return false;
    }

    return true;
}
} // namespace script_helpers

bool callScriptIfEnabled(tr_torrent const* tor, TrScript type, tr_spawn_callback on_exit = {})
{
    using namespace script_helpers;

    auto const* session = tor->session;

    if (tr_sessionIsScriptEnabled(session, type))
    {
        return torrentCallScript(tor, session->script(type), std::move(on_exit));
    }

    return false;
}

} // namespace

bool tr_torrent::call_script_if_enabled(TrScript type, tr_spawn_callback on_exit)
{
    return callScriptIfEnabled(this, type, std::move(on_exit));
}

bool tr_torrent::call_script_with_locked_data(TrScript type)
{
    auto const tor_id = id();
    auto* const session_ptr = this->session;

    // Let the script move or delete the data: no descriptor may stay open and
    // the daemon must not read or write these files while the script runs.
    lock_data();

    if (!call_script_if_enabled(
            type,
            [session_ptr, tor_id](int /*exit_status*/)
            {
                session_ptr->run_in_session_thread(
                    [session_ptr, tor_id]()
                    {
                        if (auto* const tor = session_ptr->torrents().get(tor_id); tor != nullptr)
                        {
                            tor->unlock_data();
                        }
                    });
            }))
    {
        unlock_data();
        return false;
    }

    return true;
}

// ---

void tr_torrent::stop_if_seed_limit_reached()
{
    if (!is_running() || is_stopping_ || !is_done())
    {
        return;
    }

    /* if we're seeding and reach our seed ratio limit, stop the torrent */
    if (tr_torrentIsSeedRatioDone(this))
    {
        tr_logAddInfoTor(this, _("Seed ratio reached; pausing torrent"));
        stop_soon();
        session->onRatioLimitHit(id());
    }
    /* if we're seeding and reach our inactivity limit, stop the torrent */
    else if (auto const secs_left = idle_seconds_left(tr_time()); secs_left && *secs_left <= time_t{})
    {
        tr_logAddInfoTor(this, _("Seeding idle limit reached; pausing torrent"));

        stop_soon();
        finished_seeding_by_idle_ = true;
        session->onIdleLimitHit(id());
    }

    if (is_stopping_)
    {
        call_script_with_locked_data(TR_SCRIPT_ON_TORRENT_DONE_SEEDING);
    }
}

// --- Queue

void tr_torrentSetQueuePosition(tr_torrent* tor, size_t queue_position)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_queue_position(queue_position);
}

void tr_torrent::queue_move_top(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(std::views::reverse(torrents), tr_torrent::CompareQueuePosition);
    for (auto* const tor : torrents)
    {
        tor->set_queue_position(tr_torrent_queue::MinQueuePosition);
    }
}

void tr_torrent::queue_move_up(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(torrents, tr_torrent::CompareQueuePosition);
    for (auto last_consecutive_pos = tr_torrent_queue::MinQueuePosition; auto* const tor : torrents)
    {
        if (auto const pos = tor->queue_position(); pos != last_consecutive_pos)
        {
            tor->set_queue_position(pos - 1U);
        }
        else
        {
            ++last_consecutive_pos;
        }
    }
}

void tr_torrent::queue_move_down(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(!torrents_in.empty() && std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(std::views::reverse(torrents), tr_torrent::CompareQueuePosition);
    for (auto last_consecutive_pos =
             torrents.front()->session->torrent_queue().size() - 1U + tr_torrent_queue::MinQueuePosition;
         auto* const tor : torrents)
    {
        if (auto const pos = tor->queue_position(); pos != last_consecutive_pos)
        {
            tor->set_queue_position(pos + 1U);
        }
        else
        {
            --last_consecutive_pos;
        }
    }
}

void tr_torrent::queue_move_bottom(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(torrents, tr_torrent::CompareQueuePosition);
    for (auto* const tor : torrents)
    {
        tor->set_queue_position(tr_torrent_queue::MaxQueuePosition);
    }
}

// --- Start, Stop

namespace
{
namespace start_stop_helpers
{
bool torrentShouldQueue(tr_torrent const* const tor)
{
    tr_direction const dir = tor->queue_direction();

    return tor->session->count_queue_free_slots(dir) == 0;
}

void freeTorrent(tr_torrent* tor)
{
    auto const lock = tor->unique_lock();

    TR_ASSERT(!tor->is_running());

    tr_session* session = tor->session;

    tor->doomed_(tor);

    session->announcer_->removeTorrent(tor);

    session->torrents().remove(tor, tr_time());

    if (!session->isClosing())
    {
        session->torrent_queue().remove(tor->id());
    }

    delete tor;
}
} // namespace start_stop_helpers
} // namespace

// has_any_local_data is true or false if we know whether or not local data exists,
// or unset if we don't know and need to check for ourselves
void tr_torrent::start(bool bypass_queue, std::optional<bool> has_any_local_data)
{
    using namespace start_stop_helpers;

    auto const lock = unique_lock();

    switch (activity())
    {
    case TR_STATUS_SEED:
    case TR_STATUS_DOWNLOAD:
        return; /* already started */

    case TR_STATUS_SEED_WAIT:
    case TR_STATUS_DOWNLOAD_WAIT:
        if (!bypass_queue)
        {
            return; /* already queued */
        }

        break;

    case TR_STATUS_CHECK:
    case TR_STATUS_CHECK_WAIT:
        /* verifying right now... wait until that's done so
         * we'll know what completeness to use/announce */
        return;

    case TR_STATUS_SCRIPT_RUNNING:
        return; /* the torrent-done script owns the torrent */

    case TR_STATUS_MOVING:
    case TR_STATUS_PENDING_MOVE:
        if (is_move_in_progress())
        {
            // The data is being relocated right now. Starting would reopen the
            // files being moved; remember the request and start after the move.
            resume_after_move_ = true;
            return;
        }

        if (is_running())
        {
            return; /* already running */
        }

        break;

    case TR_STATUS_SPACE_PAUSED:
        break;

    case TR_STATUS_STOPPED:
        if (!bypass_queue && torrentShouldQueue(this))
        {
            set_is_queued();
            return;
        }

        break;
    }

    /* don't allow the torrent to be started if the files disappeared */
    if (set_local_error_if_files_disappeared(this, has_any_local_data))
    {
        return;
    }

    /* allow finished torrents to be resumed */
    if (tr_torrentIsSeedRatioDone(this))
    {
        tr_logAddInfoTor(this, _("Restarted manually -- disabling its seed ratio"));
        set_seed_ratio_mode(TR_RATIOLIMIT_UNLIMITED);
    }

    is_running_ = true;
    set_dirty();
    session->run_in_session_thread([this]() { start_in_session_thread(); });
}

void tr_torrent::start_in_session_thread()
{
    using namespace start_stop_helpers;

    TR_ASSERT(session->am_in_session_thread());
    auto const lock = unique_lock();

    if (!is_done())
    {
        static_cast<void>(prefer_incomplete_dir_for_space());
    }

    // Don't let downloading push a directory below its minimum free space.
    if (!is_done() && session->wouldViolateMinFreeSpace(this))
    {
        space_paused_ = true;
        is_running_ = false;
        set_is_queued(false);
        set_dirty();
        tr_logAddInfoTor(this, _("Waiting for free space"));
        return;
    }
    space_paused_ = false;

    // We are after `torrentStart` and before announcing to trackers/peers,
    // so now is the best time to create wanted empty files.
    create_empty_files();

    recheck_completeness();

    // A completed torrent may still have its data in the staging directory.
    // Re-enqueue the completion move when it is started again, so the move is
    // retried and the torrent doesn't silently stay in "seeding" from staging.
    if (is_done() && !all_wanted_files_in(download_dir().sv()))
    {
        session->enqueueDoneAction(id());
    }

    // recheck_completeness() or the enqueue above may have started a move that
    // stopped the torrent again. Do not announce or seed until it finishes;
    // the completion callback starts the torrent when resume_after_move_ is set.
    if (is_move_in_progress())
    {
        resume_after_move_ = true;
        return;
    }

    set_is_queued(false);

    time_t const now = tr_time();

    is_running_ = true;
    date_started_ = now;
    mark_changed();
    error().clear();
    finished_seeding_by_idle_ = false;

    bytes_uploaded_.start_new_session();
    bytes_downloaded_.start_new_session();
    bytes_corrupt_.start_new_session();
    set_dirty();

    session->announcer_->startTorrent(this);
    lpdAnnounceAt = now;
    started_(this);
}

void tr_torrent::stop_now()
{
    TR_ASSERT(session->am_in_session_thread());
    auto const lock = unique_lock();

    auto const now = tr_time();
    seconds_downloading_before_current_start_ = seconds_downloading(now);
    seconds_seeding_before_current_start_ = seconds_seeding(now);

    is_running_ = false;
    is_stopping_ = false;
    resume_after_move_ = false;
    mark_changed();

    if (!session->isClosing())
    {
        tr_logAddInfoTor(this, _("Pausing torrent"));
    }

    session->verify_remove(this);

    stopped_(this);
    session->announcer_->stopTorrent(this);

    session->local_data.close_torrent(id());

    if (!is_deleting_)
    {
        save_resume_file();
    }

    set_is_queued(false);
}

// By-value: arguments are moved into the session-thread work item.
void tr_torrentRemoveInSessionThread(
    tr_torrent* tor,
    bool const delete_flag,
    tr_torrent_remove_func remove_func) // NOLINT(performance-unnecessary-value-param)
{
    auto const lock = tor->unique_lock();

    tor->session->releaseMoveReservation(tor->id());

    if (tor->is_move_in_progress())
    {
        // The move worker still holds a pointer to this torrent and is
        // touching its files. Freeing it now would race with the move, so
        // remember the request and let the move callback finish the removal.
        tor->remove_after_move_ = true;
        tor->remove_after_move_delete_flag_ = delete_flag;
        tor->remove_after_move_func_ = std::move(remove_func);
        tor->start_when_stable_ = false;
        tor->stop_now();
        return;
    }

    if (delete_flag && tor->has_metainfo())
    {
        // ensure the files are all closed and idle before moving
        tor->session->local_data.close_torrent(tor->id());
        tor->session->verify_remove(tor);

        if (!remove_func)
        {
            remove_func = tr_sys_path_remove;
        }

        auto const dirs = std::array<std::string_view, 3>{
            tor->current_dir().sv(),
            tor->download_dir().sv(),
            tor->incomplete_dir().sv(),
        };
        auto seen = std::vector<std::string_view>{};

        for (auto const dir : dirs)
        {
            if (std::empty(dir) || std::ranges::find(seen, dir) != std::end(seen))
            {
                continue;
            }

            seen.push_back(dir);

            auto error = tr_error{};
            tor->files().remove(dir, tor->name(), remove_func, &error);
            if (error)
            {
                tr_logAddWarnTor(
                    tor,
                    fmt::format(
                        fmt::runtime(_("Couldn't remove all torrent files: {error} ({error_code})")),
                        fmt::arg("error", error.message()),
                        fmt::arg("error_code", error.code())));
            }
        }
    }

    tr_torrentFreeInSessionThread(tor);
}

void tr_torrentStop(tr_torrent* tor)
{
    if (!tr_isTorrent(tor))
    {
        return;
    }

    auto const lock = tor->unique_lock();

    tor->space_paused_ = false;
    tor->start_when_stable_ = false;
    tor->set_dirty();
    tor->session->run_in_session_thread([tor]() { tor->stop_now(); });
}

void tr_torrent::pause_for_space()
{
    space_paused_ = true;

    auto const lock = unique_lock();
    start_when_stable_ = true;
    set_dirty();
    session->run_in_session_thread([this]() { stop_now(); });
}

void tr_torrent::resume_after_space()
{
    space_paused_ = false;
    set_dirty();

    auto const dir = queue_direction();

    if (session->queueEnabled(dir))
    {
        // Queue the torrent instead of starting it immediately. When several
        // torrents are resumed after space is freed, the queue timer starts
        // them in queue order instead of arbitrary torrent-iteration order.
        set_is_queued();
    }
    else
    {
        tr_torrentStart(this);
    }
}

void tr_torrent::resume_pending_move()
{
    if (!is_done())
    {
        // The torrent stopped being complete while a completion move was
        // pending (e.g. a file was made wanted again). There is nothing left to
        // move, so drop the stale flag instead of waiting for a move that can
        // never happen.
        if (is_pending_move())
        {
            set_pending_move(false);
        }

        return;
    }

    // Recompute whether a completion move is still needed instead of trusting
    // current_dir(), which is derived from a single file and can already point
    // at the target after a partial move.
    auto const has_incomplete_data = !std::empty(incomplete_dir()) && has_wanted_files_in(incomplete_dir().sv());
    auto const has_current_data = has_wanted_files_in(current_dir().sv());

    if (has_incomplete_data || (current_dir() != download_dir() && has_current_data))
    {
        session->enqueueDoneAction(id());
    }
}

void tr_torrentRemove(tr_torrent* tor, bool delete_flag, tr_torrent_remove_func remove_func)
{
    using namespace start_stop_helpers;

    tr_return_if_fail(tr_isTorrent(tor));

    tor->is_deleting_ = true;

    tor->session->run_in_session_thread(tr_torrentRemoveInSessionThread, tor, delete_flag, std::move(remove_func));
}

void tr_torrentFreeInSessionThread(tr_torrent* tor)
{
    using namespace start_stop_helpers;

    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(tor->session->am_in_session_thread());

    if (!tor->session->isClosing())
    {
        tr_logAddInfoTor(tor, _("Removing torrent"));
    }

    tor->set_dirty(!tor->is_deleting_);
    tor->stop_now();

    if (tor->is_deleting_)
    {
        tr_torrent_metainfo::remove_file(tor->session->torrentDir(), tor->name(), tor->info_hash_string(), ".torrent"sv);
        tr_torrent_metainfo::remove_file(tor->session->torrentDir(), tor->name(), tor->info_hash_string(), ".magnet"sv);
        tr_torrent_metainfo::remove_file(tor->session->resumeDir(), tor->name(), tor->info_hash_string(), ".resume"sv);
    }

    freeTorrent(tor);
}

// ---

// Sniff out newly-added seeds so that they can skip the verify step
bool tr_torrent::is_new_torrent_a_seed()
{
    if (!has_metainfo())
    {
        return false;
    }

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        // it's not a new seed if a file is missing
        auto const found = find_file(i);
        if (!found)
        {
            return false;
        }

        // it's not a new seed if a file is partial
        if (tr_strv_ends_with(found->filename(), tr_torrent_files::PartialFileSuffix))
        {
            return false;
        }

        // it's not a new seed if a file size is wrong
        if (found->size != file_size(i))
        {
            return false;
        }

        // it's not a new seed if it was modified after it was added
        if (found->last_modified_at >= date_added_)
        {
            return false;
        }
    }

    // check the first piece
    return true;
}

void tr_torrent::on_metainfo_updated()
{
    completion_ = tr_completion{ this, &block_info() };
    obfuscated_hash_ = tr_sha1::digest("req2"sv, info_hash());
    fpm_ = tr_file_piece_map{ metainfo_ };
    file_mtimes_.resize(file_count());
    file_priorities_ = tr_file_priorities{ &fpm_ };
    files_wanted_ = tr_files_wanted{ &fpm_ };
    checked_pieces_ = tr_bitfield{ size_t(piece_count()) };
}

void tr_torrent::on_metainfo_completed()
{
    // we can look for files now that we know what files are in the torrent
    refresh_current_dir();

    callScriptIfEnabled(this, TR_SCRIPT_ON_TORRENT_ADDED);

    if (session->shouldFullyVerifyAddedTorrents() || !is_new_torrent_a_seed())
    {
        // Potentially, we are in `tr_torrent::init`,
        // and we don't want any file created before `tr_torrent::start`
        // so we Verify but we don't Create files.
        tr_torrentVerify(this);
    }
    else
    {
        completion_.set_has_all();
        recheck_completeness();
        date_done_ = date_added_; // Must be after recheck_completeness()

        if (start_when_stable_)
        {
            start(false, {});
        }
        else if (is_running())
        {
            stop_soon();
        }
    }
}

void tr_torrent::init(tr_ctor const& ctor)
{
    session = ctor.session();
    TR_ASSERT(session != nullptr);
    auto const lock = unique_lock();

    auto const now_sec = tr_time();

    on_metainfo_updated();

    if (auto dir = ctor.download_dir(TR_FORCE); !std::empty(dir))
    {
        download_dir_ = dir;
    }
    else if (dir = ctor.download_dir(TR_FALLBACK); !std::empty(dir))
    {
        download_dir_ = dir;
    }

    if (tr_sessionIsIncompleteDirEnabled(session))
    {
        auto const& dir = ctor.incomplete_dir();
        incomplete_dir_ = !std::empty(dir) ? dir : session->incompleteDir();
    }

    bandwidth().set_parent(&session->top_bandwidth_);
    bandwidth().set_priority(ctor.bandwidth_priority());
    error().clear();
    finished_seeding_by_idle_ = false;

    set_labels(ctor.labels());

    session->addTorrent(this);

    TR_ASSERT(bytes_downloaded_.during_this_session() == 0U);
    TR_ASSERT(bytes_uploaded_.during_this_session() == 0);

    mark_changed();

    // these are defaults that will be overwritten by the resume file
    date_added_ = now_sec;
    set_sequential_download(session->sequential_download());
    set_auto_priority(session->autoPriorityEnabled());

    tr_resume::fields_t loaded = {};

    {
        // tr_resume::load() calls a lot of tr_torrentSetFoo() methods
        // that set things as dirty, but... these settings being loaded are
        // the same ones that would be saved back again, so don't let them
        // affect the 'is dirty' flag.
        auto const was_dirty = is_dirty();
        auto resume_helper = ResumeHelper{ *this };
        loaded = tr_resume::load(this, resume_helper, tr_resume::All, ctor);
        set_dirty(was_dirty);
        tr_torrent_metainfo::migrate_file(session->torrentDir(), name(), info_hash_string(), ".torrent"sv);
    }

    completeness_ = completion_.status();

    ctor.init_torrent_priorities(*this);
    ctor.init_torrent_wanted(*this);

    refresh_current_dir();

    if ((loaded & tr_resume::Speedlimit) == 0)
    {
        use_speed_limit(tr_direction::Up, false);
        set_speed_limit(tr_direction::Up, session->speed_limit(tr_direction::Up));
        use_speed_limit(tr_direction::Down, false);
        set_speed_limit(tr_direction::Down, session->speed_limit(tr_direction::Down));
        tr_torrentUseSessionLimits(this, true);
    }

    if ((loaded & tr_resume::Ratiolimit) == 0)
    {
        set_seed_ratio_mode(TR_RATIOLIMIT_GLOBAL);
        set_seed_ratio(session->desiredRatio());
    }

    if ((loaded & tr_resume::Idlelimit) == 0)
    {
        set_idle_limit_mode(TR_IDLELIMIT_GLOBAL);
        set_idle_limit_minutes(session->idleLimitMinutes());
    }

    auto has_any_local_data = std::optional<bool>{};
    if ((loaded & tr_resume::Progress) != 0)
    {
        // if tr_resume::load() loaded progress info, then initCheckedPieces()
        // has already looked for local data on the filesystem
        has_any_local_data = std::ranges::any_of(file_mtimes_, [](auto mtime) { return mtime > 0; });
    }

    auto const file_path = store_file();

    // if we don't have a local .torrent or .magnet file already,
    // assume the torrent is new
    bool const is_new_torrent = !tr_sys_path_exists(file_path);

    if (is_new_torrent)
    {
        auto error = tr_error{};

        if (has_metainfo()) // torrent file
        {
            ctor.save(file_path, &error);
        }
        else // magnet link
        {
            auto const magnet_link = magnet();
            tr_file_save(file_path, magnet_link, &error);
        }

        if (error)
        {
            this->error().set_local_error(
                fmt::format(
                    fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                    fmt::arg("path", file_path),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));
        }
    }

    torrent_announcer = session->announcer_->addTorrent(this, &tr_torrent::on_tracker_response);

    if (auto const has_metainfo = this->has_metainfo(); is_new_torrent && has_metainfo)
    {
        on_metainfo_completed();
    }
    else if (start_when_stable_)
    {
        auto const bypass_queue = !has_metainfo; // to fetch metainfo from peers
        start(bypass_queue, has_any_local_data);
    }
    else
    {
        set_local_error_if_files_disappeared(this, has_any_local_data);
    }

    // Recover from the bug reported at https://github.com/transmission/transmission/issues/6899
    if (is_done() && date_done_ == time_t{})
    {
        date_done_ = now_sec;
    }

    apply_auto_priorities();
}

void tr_torrent::set_metainfo(tr_torrent_metainfo tm)
{
    TR_ASSERT(!has_metainfo());
    metainfo_ = std::move(tm);
    on_metainfo_updated();

    got_metainfo_(this);
    session->onMetadataCompleted(id());
    set_dirty();
    mark_edited();

    on_metainfo_completed();
    this->on_announce_list_changed();
    apply_auto_priorities();

    if (metadata_only_)
    {
        // The metadata is complete, so there is nothing left to fetch.
        // Clear the request and stop instead of downloading the data.
        set_metadata_only(false);
        tr_logAddInfoTor(this, _("Metadata is complete, stopping metadata-only torrent"));

        if (is_running() || start_when_stable_)
        {
            tr_torrentStop(this);
        }
    }
}

tr_torrent* tr_torrentNew(tr_ctor* ctor, tr_torrent** setme_duplicate_of)
{
    TR_ASSERT(ctor != nullptr);
    auto* const session = ctor->session();
    TR_ASSERT(session != nullptr);

    // is the metainfo valid?
    auto metainfo = ctor->steal_metainfo();
    if (std::empty(metainfo.info_hash_string()))
    {
        return nullptr;
    }

    // is it a duplicate?
    if (auto* const duplicate_of = session->torrents().get(metainfo.info_hash()); duplicate_of != nullptr)
    {
        if (setme_duplicate_of != nullptr)
        {
            *setme_duplicate_of = duplicate_of;
        }

        return nullptr;
    }

    auto* const tor = new tr_torrent{ std::move(metainfo) };
    tor->verify_done_callback_ = ctor->steal_verify_done_callback();
    tor->init(*ctor);
    return tor;
}

// --- Location

namespace
{
namespace location_helpers
{
size_t buildSearchPathArray(tr_torrent const* tor, std::string_view* paths)
{
    auto* walk = paths;

    if (auto const& path = tor->download_dir(); !std::empty(path))
    {
        *walk++ = path.sv();
    }

    if (auto const& path = tor->incomplete_dir(); !std::empty(path))
    {
        *walk++ = path.sv();
    }

    return walk - paths;
}
} // namespace location_helpers
} // namespace

void tr_torrent::set_location(
    std::string_view location,
    bool move_from_old_path,
    int volatile* setme_state,
    std::string_view source_dir)
{
    if (setme_state != nullptr)
    {
        *setme_state = TR_LOC_MOVING;
    }

    auto const tor_id = id();

    session->run_in_session_thread(
        [session = this->session,
         tor_id,
         path = std::string(location),
         move_from_old_path,
         setme_state,
         source = std::string(source_dir)]() mutable
        {
            auto* const outer_tor = session->torrents().get(tor_id);
            if (outer_tor == nullptr)
            {
                return;
            }

            if (!move_from_old_path)
            {
                // The caller declares that the data is already at the new
                // location. Clear any pending-move state so the torrent does
                // not stay reported as TR_STATUS_PENDING_MOVE forever.
                outer_tor->set_pending_move(false);
                outer_tor->set_move_in_progress(false);
                outer_tor->resume_after_move_ = false;
                outer_tor->set_download_dir(path);
                if (setme_state != nullptr)
                {
                    *setme_state = TR_LOC_DONE;
                }

                return;
            }

            // Stop seeding while the data is relocated. The move runs on a
            // worker thread, so unlike a synchronous move the session keeps
            // running: connected peers would keep reopening the files and on
            // Windows the move would fail or leave data split between the old
            // and new directories. Resume after a successful move.
            auto const resume_after_move = outer_tor->is_done() && (outer_tor->is_running() || outer_tor->start_when_stable_);
            if (outer_tor->is_done() && outer_tor->is_running())
            {
                tr_torrentStop(outer_tor);
            }

            outer_tor->resume_after_move_ = resume_after_move;
            outer_tor->set_move_in_progress(true);
            session->verify_remove(outer_tor);

            auto old_path = !std::empty(source) ? std::move(source) : std::string{ outer_tor->current_dir() };
            auto const top_name = std::string{ outer_tor->name() };
            session->local_data.move(
                tor_id,
                old_path,
                path,
                top_name,
                session->movePartialFilesEnabled(),
                [session, tor_id, path, old_path, setme_state](tr_torrent_id_t, tr_error const& error) mutable
                {
                    auto lock = session->unique_lock();
                    session->releaseMoveReservation(tor_id);
                    auto* const tor = session->torrents().get(tor_id);
                    if (!tor)
                    {
                        // The torrent was removed while its data was moving,
                        // e.g. by an external importer. The completion queue
                        // still has to advance, otherwise every later completed
                        // torrent would stay stuck waiting for this callback.
                        session->run_in_session_thread([session, tor_id]() { session->onDoneMoveFinished(tor_id, false); });
                        return;
                    }

                    if (error)
                    {
                        tor->error().set_local_error(
                            fmt::format(
                                fmt::runtime(_("Couldn't move '{old_path}' to '{path}': {error} ({error_code})")),
                                fmt::arg("old_path", old_path),
                                fmt::arg("path", path),
                                fmt::arg("error", error.message()),
                                fmt::arg("error_code", error.code())));
                        tr_torrentStop(tor);

                        session->run_in_session_thread(
                            [session, tor_id]()
                            {
                                if (auto* const moved_tor = session->torrents().get(tor_id); moved_tor != nullptr)
                                {
                                    moved_tor->set_move_in_progress(false);
                                    moved_tor->resume_after_move_ = false;
                                    if (std::exchange(moved_tor->remove_after_move_, false))
                                    {
                                        tr_torrentRemoveInSessionThread(
                                            moved_tor,
                                            moved_tor->remove_after_move_delete_flag_,
                                            std::move(moved_tor->remove_after_move_func_));
                                    }
                                }

                                session->onDoneMoveFinished(tor_id, false);
                            });

                        if (setme_state != nullptr)
                        {
                            *setme_state = TR_LOC_ERROR;
                        }

                        return;
                    }

                    if (tor->is_done() && !tor->all_wanted_files_in(path))
                    {
                        tor->error().set_local_error(_("Move finished but not all wanted files are in the destination"));
                        tr_torrentStop(tor);

                        session->run_in_session_thread(
                            [session, tor_id]()
                            {
                                if (auto* const moved_tor = session->torrents().get(tor_id); moved_tor != nullptr)
                                {
                                    moved_tor->set_move_in_progress(false);
                                    moved_tor->resume_after_move_ = false;
                                    if (std::exchange(moved_tor->remove_after_move_, false))
                                    {
                                        tr_torrentRemoveInSessionThread(
                                            moved_tor,
                                            moved_tor->remove_after_move_delete_flag_,
                                            std::move(moved_tor->remove_after_move_func_));
                                    }
                                }

                                session->onDoneMoveFinished(tor_id, false);
                            });

                        if (setme_state != nullptr)
                        {
                            *setme_state = TR_LOC_ERROR;
                        }

                        return;
                    }

                    auto const old_paths = std::array<std::string_view, 1>{ old_path };
                    auto const has_leftovers = !tr_sys_path_is_same(old_path, path) &&
                        tor->files().has_any_local_data(std::data(old_paths), std::size(old_paths));

                    tor->set_download_dir(path);

                    // Keep the staging directory when partial files were left
                    // behind: they are still needed for seeding. Also preserve
                    // an explicit per-torrent staging directory after a
                    // completed move. Drop only the session fallback.
                    if (!has_leftovers && (!tor->is_done() || tor->incomplete_dir_.sv() == session->incompleteDir()))
                    {
                        tor->incomplete_dir_.clear();
                    }

                    tor->current_dir_ = tor->download_dir();

                    auto const resume = std::exchange(tor->resume_after_move_, false);
                    session->run_in_session_thread(
                        [session, tor_id, resume]()
                        {
                            if (auto* const moved_tor = session->torrents().get(tor_id); moved_tor != nullptr)
                            {
                                moved_tor->set_move_in_progress(false);

                                if (std::exchange(moved_tor->remove_after_move_, false))
                                {
                                    tr_torrentRemoveInSessionThread(
                                        moved_tor,
                                        moved_tor->remove_after_move_delete_flag_,
                                        std::move(moved_tor->remove_after_move_func_));
                                }
                                else if (resume)
                                {
                                    moved_tor->start(false, {});
                                }
                            }

                            session->onDoneMoveFinished(tor_id, true);
                        });

                    if (setme_state != nullptr)
                    {
                        *setme_state = TR_LOC_DONE;
                    }
                });
        });
}

void tr_torrentSetLocation(tr_torrent* tor, char const* location, bool move_from_old_path, int volatile* setme_state)
{
    tr_return_if_fail(tr_isTorrent(tor));
    tr_return_if_fail(location != nullptr);
    tr_return_if_fail(*location != '\0');

    tor->set_location(location, move_from_old_path, setme_state);
}

std::optional<tr_torrent_files::FoundFile> tr_torrent::find_file(tr_file_index_t file_index) const
{
    using namespace location_helpers;

    auto paths = std::array<std::string_view, 4>{};
    auto const n_paths = buildSearchPathArray(this, std::data(paths));
    return files().find(file_index, std::data(paths), n_paths);
}

bool tr_torrent::has_any_local_data() const
{
    using namespace location_helpers;

    auto paths = std::array<std::string_view, 4>{};
    auto const n_paths = buildSearchPathArray(this, std::data(paths));
    return files().has_any_local_data(std::data(paths), n_paths);
}

bool tr_torrent::has_wanted_files_in(std::string_view const dir) const
{
    if (std::empty(dir))
    {
        return false;
    }

    auto const paths = std::array<std::string_view, 1>{ dir };

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (!file_is_wanted(i) || file_size(i) == 0U)
        {
            continue;
        }

        if (files().find(i, std::data(paths), std::size(paths)))
        {
            return true;
        }
    }

    return false;
}

bool tr_torrent::all_wanted_files_in(std::string_view const dir) const
{
    if (std::empty(dir))
    {
        return false;
    }

    auto const paths = std::array<std::string_view, 1>{ dir };

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (!file_is_wanted(i) || file_size(i) == 0U)
        {
            continue;
        }

        if (!files().find(i, std::data(paths), std::size(paths)))
        {
            return false;
        }
    }

    return true;
}

uint64_t tr_torrent::size_on_disk(std::string_view const dir) const
{
    auto total = uint64_t{};
    auto const base = std::empty(dir) ? current_dir().sv() : dir;

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        auto const path = tr_pathbuf{ base, '/', files().path(i) };

        auto bytes = tr_sys_path_get_size_on_disk(path.sv());
        if (bytes == 0)
        {
            auto const partial = tr_pathbuf{ path, ".part"sv };
            if (tr_sys_path_exists(partial.sv()))
            {
                bytes = tr_sys_path_get_size_on_disk(partial.sv());
            }
        }

        total += bytes;
    }

    return total;
}

uint64_t tr_torrent::move_need_bytes(std::string_view const dir) const
{
    auto const base = std::empty(dir) ? current_dir().sv() : dir;
    auto const paths = std::array<std::string_view, 1>{ base };
    auto const move_partials = session != nullptr && session->movePartialFilesEnabled();
    auto const rename_partials = session != nullptr && session->isIncompleteFileNamingEnabled();
    auto const done = is_done();

    auto total = uint64_t{};

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        auto const found = files().find(i, std::data(paths), std::size(paths));
        if (!found)
        {
            continue;
        }

        auto const is_partial = tr_strv_ends_with(found->filename().sv(), tr_torrent_files::PartialFileSuffix);
        auto const is_wanted = file_is_wanted(i);

        // Mirror tr_torrent_files::move(): a completion move takes only the
        // wanted files, and among them a partial file only when it is going to
        // be renamed from .part. Other moves follow move_partial_files.
        if (done && !is_wanted)
        {
            continue;
        }

        auto const partial_can_move = done ? (rename_partials && is_wanted) : move_partials;
        if (is_partial && !partial_can_move)
        {
            continue;
        }

        total += tr_sys_path_get_size_on_disk(found->filename().sv());
    }

    return total;
}

void tr_torrentSetDownloadDir(tr_torrent* tor, std::string_view const path)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (tor->download_dir_ != path)
    {
        tor->set_download_dir(path, true);
    }
}

std::string_view tr_torrentGetDownloadDir(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), "");

    return tor->download_dir().sv();
}

std::string_view tr_torrentGetCurrentDir(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), "");

    return tor->current_dir().sv();
}

void tr_torrentChangeMyPort(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (tor->is_running())
    {
        tr_announcerChangeMyPort(tor);
    }
}

// ---

namespace
{
namespace manual_update_helpers
{
void torrentManualUpdateImpl(tr_torrent* const tor)
{
    TR_ASSERT(tr_isTorrent(tor));

    if (tor->is_running())
    {
        tr_announcerManualAnnounce(tor);
    }
}
} // namespace manual_update_helpers
} // namespace

void tr_torrentManualUpdate(tr_torrent* tor)
{
    using namespace manual_update_helpers;

    tr_return_if_fail(tr_isTorrent(tor));

    tor->session->run_in_session_thread(torrentManualUpdateImpl, tor);
}

bool tr_torrentCanManualUpdate(tr_torrent const* tor)
{
    return tr_isTorrent(tor) && tor->is_running() && tr_announcerCanManualAnnounce(tor);
}

// ---

tr_stat tr_torrent::stats() const
{
    static auto constexpr IsStalled = [](tr_torrent const* const tor, std::optional<time_t> idle_secs)
    {
        return tor->session->queueStalledEnabled() &&
            idle_secs > static_cast<time_t>(tor->session->queueStalledMinutes() * 60U);
    };

    auto const lock = unique_lock();

    auto const now_msec = tr_time_msec();
    auto const now_sec = tr_time();

    auto const swarm_stats = this->swarm != nullptr ? tr_swarmGetStats(this->swarm) : tr_swarm_stats{};
    auto const activity = this->activity();
    auto const idle_seconds = this->idle_seconds(now_sec);

    auto stats = tr_stat{};

    stats.id = this->id();
    stats.activity = activity;
    stats.error = this->error().error_type();
    stats.queue_position = queue_position();
    stats.idle_secs = idle_seconds ? *idle_seconds : time_t{ -1 };
    stats.is_stalled = IsStalled(this, idle_seconds);
    stats.error_string = this->error().errmsg();

    stats.peers_connected = swarm_stats.peer_count;
    stats.peers_sending_to_us = swarm_stats.active_peer_count[static_cast<uint8_t>(tr_direction::Down)];
    stats.peers_getting_from_us = swarm_stats.active_peer_count[static_cast<uint8_t>(tr_direction::Up)];
    stats.webseeds_sending_to_us = swarm_stats.active_webseed_count;

    for (int i = 0; i < TR_PEER_FROM_N_TYPES; i++)
    {
        stats.peers_from[i] = swarm_stats.peer_from_count[i];
        stats.known_peers_from[i] = swarm_stats.known_peer_from_count[i];
    }

    auto const piece_upload_speed = bandwidth().get_piece_speed(now_msec, tr_direction::Up);
    auto const piece_download_speed = bandwidth().get_piece_speed(now_msec, tr_direction::Down);
    stats.piece_upload_speed = piece_upload_speed;
    stats.piece_download_speed = piece_download_speed;

    stats.percent_complete = static_cast<float>(this->completion_.percent_complete());
    stats.metadata_percent_complete = static_cast<float>(get_metadata_percent());

    stats.percent_done = static_cast<float>(this->completion_.percent_done());
    stats.left_until_done = this->completion_.left_until_done();
    stats.size_when_done = this->completion_.size_when_done();

    auto const verify_progress = this->verify_progress();
    stats.recheck_progress = verify_progress.value_or(0.0);
    stats.activity_date = this->date_active_;
    stats.added_date = this->date_added_;
    stats.done_date = this->date_done_;
    stats.edit_date = this->date_edited_;
    stats.start_date = this->date_started_;
    stats.seconds_seeding = this->seconds_seeding(now_sec);
    stats.seconds_downloading = this->seconds_downloading(now_sec);

    stats.corrupt_ever = this->bytes_corrupt_.ever();
    stats.downloaded_ever = this->bytes_downloaded_.ever();
    stats.uploaded_ever = this->bytes_uploaded_.ever();
    stats.have_valid = this->completion_.has_valid();
    stats.have_unchecked = this->has_total() - stats.have_valid;
    stats.desired_available = tr_peerMgrGetDesiredAvailable(this);

    stats.upload_ratio = static_cast<float>(tr_getRatio(stats.uploaded_ever, this->size_when_done()));

    auto seed_ratio_bytes_left = uint64_t{};
    auto seed_ratio_bytes_goal = uint64_t{};
    bool const seed_ratio_applies = tr_torrentGetSeedRatioBytes(this, &seed_ratio_bytes_left, &seed_ratio_bytes_goal);

    // eta, etaIdle
    stats.eta = TR_ETA_NOT_AVAIL;
    stats.eta_idle = TR_ETA_NOT_AVAIL;
    if (activity == TR_STATUS_DOWNLOAD)
    {
        if (auto const eta_speed_byps = eta_speed_.update(now_msec, piece_download_speed).base_quantity(); eta_speed_byps == 0U)
        {
            stats.eta = TR_ETA_UNKNOWN;
        }
        else if (stats.left_until_done <= stats.desired_available || webseed_count() >= 1U)
        {
            stats.eta = static_cast<time_t>(stats.left_until_done / eta_speed_byps);
        }
    }
    else if (activity == TR_STATUS_SEED)
    {
        auto const eta_speed_byps = eta_speed_.update(now_msec, piece_upload_speed).base_quantity();

        if (seed_ratio_applies)
        {
            stats.eta = eta_speed_byps == 0U ? TR_ETA_UNKNOWN : static_cast<time_t>(seed_ratio_bytes_left / eta_speed_byps);
        }

        if (eta_speed_byps < 1U)
        {
            if (auto const secs_left = idle_seconds_left(now_sec); secs_left)
            {
                stats.eta_idle = *secs_left;
            }
        }
    }

    /* stats.haveValid is here to make sure a torrent isn't marked 'finished'
     * when the user hits "uncheck all" prior to starting the torrent... */
    stats.finished = this->finished_seeding_by_idle_ ||
        (seed_ratio_applies && seed_ratio_bytes_left == 0 && stats.have_valid != 0);

    if (!seed_ratio_applies || stats.finished)
    {
        stats.seed_ratio_percent_done = 1.0F;
    }
    else if (seed_ratio_bytes_goal == 0) /* impossible? safeguard for div by zero */
    {
        stats.seed_ratio_percent_done = 0.0F;
    }
    else
    {
        stats.seed_ratio_percent_done = static_cast<float>(seed_ratio_bytes_goal - seed_ratio_bytes_left) /
            static_cast<float>(seed_ratio_bytes_goal);
    }

    /* test some of the constraints */
    TR_ASSERT(stats.size_when_done <= this->total_size());
    TR_ASSERT(stats.left_until_done <= stats.size_when_done);
    TR_ASSERT(stats.desired_available <= stats.left_until_done);
    return stats;
}

tr_stat tr_torrentStat(tr_torrent* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->stats();
}

std::vector<tr_stat> tr_torrentStat(tr_torrent* const* torrents, size_t n_torrents)
{
    tr_return_val_if_fail(torrents != nullptr, {});
    tr_return_val_if_fail(std::all_of(torrents, torrents + n_torrents, tr_isTorrent), {});

    auto ret = std::vector<tr_stat>{};

    if (n_torrents != 0U)
    {
        ret.reserve(n_torrents);

        auto const lock = torrents[0]->unique_lock();

        for (size_t idx = 0U; idx != n_torrents; ++idx)
        {
            ret.emplace_back(torrents[idx]->stats());
        }
    }

    return ret;
}

// ---

uint64_t tr_torrent::wanted_size() const
{
    auto total = uint64_t{};

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (file_is_wanted(i))
        {
            total += file_size(i);
        }
    }

    return total;
}

uint64_t tr_torrent::wanted_completed_size() const
{
    if (is_seed())
    {
        return wanted_size();
    }

    auto total = uint64_t{};

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (!file_is_wanted(i))
        {
            continue;
        }

        auto const size = file_size(i);
        if (size == 0U)
        {
            continue;
        }

        // Only files that are downloaded in full count: a partly written file
        // is not a completed file, even if some of its bytes are valid.
        if (completion_.count_has_bytes_in_span(byte_span_for_file(i)) >= size)
        {
            total += size;
        }
    }

    return total;
}

uint64_t tr_torrent::wanted_valid_size() const
{
    auto total = uint64_t{};

    for (tr_file_index_t i = 0, n = file_count(); i < n; ++i)
    {
        if (!file_is_wanted(i))
        {
            continue;
        }

        total += completion_.count_has_bytes_in_span(byte_span_for_file(i));
    }

    return total;
}

tr_file_view tr_torrentFile(tr_torrent const* tor, tr_file_index_t file)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const& subpath = tor->file_subpath(file);
    auto const priority = tor->file_priorities_.file_priority(file);
    auto const wanted = tor->files_wanted_.file_wanted(file);
    auto const length = tor->file_size(file);
    auto const [begin, end] = tor->piece_span_for_file(file);

    if (tor->is_seed() || length == 0)
    {
        return {
            .name = subpath.c_str(),
            .have = length,
            .length = length,
            .progress = 1.0,
            .beginPiece = begin,
            .endPiece = end,
            .priority = priority,
            .wanted = wanted,
        };
    }

    auto const have = tor->completion_.count_has_bytes_in_span(tor->byte_span_for_file(file));
    return {
        .name = subpath.c_str(),
        .have = have,
        .length = length,
        .progress = have >= length ? 1.0 : static_cast<double>(have) / static_cast<double>(length),
        .beginPiece = begin,
        .endPiece = end,
        .priority = priority,
        .wanted = wanted,
    };
}

size_t tr_torrentFileCount(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->file_count();
}

tr_webseed_view tr_torrentWebseed(tr_torrent const* tor, size_t nth)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_peerMgrWebseed(tor, nth);
}

size_t tr_torrentWebseedCount(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->webseed_count();
}

tr_tracker_view tr_torrentTracker(tr_torrent const* tor, size_t i)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_announcerTracker(tor, i);
}

size_t tr_torrentTrackerCount(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_announcerTrackerCount(tor);
}

tr_torrent_view tr_torrentView(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return {
        .name = tor->name().c_str(),
        .hash_string = tor->info_hash_string().c_str(),
        .comment = tor->comment().c_str(),
        .creator = tor->creator().c_str(),
        .source = tor->source().c_str(),
        .total_size = tor->total_size(),
        .date_created = tor->date_created(),
        .piece_size = tor->piece_size(),
        .n_pieces = tor->piece_count(),
        .is_private = tor->is_private(),
        .is_folder = tor->file_count() > 1 || (tor->file_count() == 1 && tr_strv_contains(tor->file_subpath(0), '/')),
    };
}

std::string tr_torrentFilename(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return std::string{ tor->torrent_file() };
}

// ---

std::vector<tr_peer_stat> tr_torrentPeers(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_peerMgrPeerStats(tor);
}

void tr_torrentAvailability(tr_torrent const* tor, int8_t* tab, int size)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (tab != nullptr && size > 0)
    {
        tr_peerMgrTorrentAvailability(tor, tab, size);
    }
}

void tr_torrentAmountFinished(tr_torrent const* tor, float* tabs, int n_tabs)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->amount_done_bins(tabs, n_tabs);
}

// --- Start/Stop Callback

void tr_torrentStart(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->start_when_stable_ = true;
    tor->start(false /*bypass_queue*/, {});
}

void tr_torrentStartNow(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->start_when_stable_ = true;
    tor->start(true /*bypass_queue*/, {});
}

bool tr_torrent::is_write_backpressured() const
{
    return session != nullptr && session->local_data.pending_write_bytes(id()) >= tr::LocalData::WriteBackpressureStartBytes;
}

void tr_torrent::lock_data()
{
    auto const lock = unique_lock();

    if (data_lock_count_++ != 0U)
    {
        return;
    }

    // Make sure the external script can move the files: no descriptor may
    // remain open while the lock is held.
    session->local_data.close_torrent_sync(id());

    // The daemon cannot read or write the data while the script owns it, so
    // pause peer and webseed traffic instead of downloading blocks that will
    // only be rejected.
    auto* const session_ptr = session;
    auto const tor_id = id();
    session->run_in_session_thread(
        [session_ptr, tor_id]()
        {
            if (auto* const tor = session_ptr->torrents().get(tor_id); tor != nullptr && tor->is_data_locked())
            {
                tr_peerMgrTorrentDataLockChanged(tor, true);
            }
        });
}

void tr_torrent::unlock_data()
{
    auto const lock = unique_lock();

    if (data_lock_count_ == 0U || --data_lock_count_ != 0U)
    {
        return;
    }

    // If the script moved or removed the data without removing the torrent,
    // surface that as a local error instead of silently re-downloading it.
    static_cast<void>(set_local_error_if_files_disappeared(this));

    auto* const session_ptr = session;
    auto const tor_id = id();
    session->run_in_session_thread(
        [session_ptr, tor_id]()
        {
            if (auto* const tor = session_ptr->torrents().get(tor_id); tor != nullptr && !tor->is_data_locked())
            {
                tr_peerMgrTorrentDataLockChanged(tor, false);
            }
        });
}

// ---

void tr_torrentVerify(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->session->run_in_session_thread(
        [tor, session = tor->session, tor_id = tor->id()]()
        {
            TR_ASSERT(session->am_in_session_thread());
            auto const lock = session->unique_lock();

            if (tor != session->torrents().get(tor_id) || tor->is_deleting_)
            {
                return;
            }

            session->verify_remove(tor);

            if (!tor->has_metainfo())
            {
                return;
            }

            if (tor->is_running())
            {
                tor->stop_now();
            }

            if (did_files_disappear(tor))
            {
                tor->error().set_local_error(
                    _("Paused torrent as no data was found! Ensure your drives are connected or use \"Set Location\", "
                      "then use \"Verify Local Data\" again. To re-download, start the torrent."));
                tor->start_when_stable_ = false;
            }

            session->verify_add(tor);
        });
}

void tr_torrent::set_verify_state(VerifyState const state)
{
    TR_ASSERT(state == VerifyState::None || state == VerifyState::Queued || state == VerifyState::Active);

    verify_state_ = state;
    verify_progress_ = {};
    mark_changed();
}

tr_torrent_metainfo const& tr_torrent::VerifyMediator::metainfo() const
{
    return tor_->metainfo_;
}

std::optional<std::string> tr_torrent::VerifyMediator::find_file(tr_file_index_t const file_index) const
{
    if (auto const found = tor_->find_file(file_index); found)
    {
        return std::string{ found->filename().sv() };
    }

    return {};
}

void tr_torrent::update_file_path(tr_file_index_t file, std::optional<bool> has_file) const
{
    auto const found = find_file(file);
    if (!found)
    {
        return;
    }

    auto const has = has_file ? *has_file : this->has_file(file);
    auto const needs_suffix = session->isIncompleteFileNamingEnabled() && !has;
    auto const oldpath = found->filename();
    auto const newpath = needs_suffix ?
        tr_pathbuf{ found->base(), '/', file_subpath(file), tr_torrent_files::PartialFileSuffix } :
        tr_pathbuf{ found->base(), '/', file_subpath(file) };

    if (tr_sys_path_is_same(oldpath, newpath))
    {
        return;
    }

    if (auto error = tr_error{}; !tr_sys_path_rename(oldpath, newpath, &error))
    {
        tr_logAddErrorTor(
            this,
            fmt::format(
                fmt::runtime(_("Couldn't move '{old_path}' to '{path}': {error} ({error_code})")),
                fmt::arg("old_path", oldpath),
                fmt::arg("path", newpath),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
    }
}

void tr_torrent::VerifyMediator::on_verify_queued()
{
    tr_logAddTraceTor(tor_, "Queued for verification");
    tor_->set_verify_state(VerifyState::Queued);
}

void tr_torrent::VerifyMediator::on_verify_started()
{
    tr_logAddDebugTor(tor_, "Verifying torrent");
    time_started_ = tr_time();
    tor_->set_verify_state(VerifyState::Active);
}

void tr_torrent::VerifyMediator::on_piece_checked(tr_piece_index_t const piece, bool const has_piece)
{
    if (auto const had_piece = tor_->has_piece(piece); !has_piece || !had_piece)
    {
        tor_->set_has_piece(piece, has_piece);
        tor_->set_dirty();
    }

    tor_->checked_pieces_.set(piece, true);
    tor_->mark_changed();
    tor_->verify_progress_ = std::clamp(
        static_cast<float>(piece + 1U) / static_cast<float>(tor_->metainfo_.piece_count()),
        0.0F,
        1.0F);
}

// (usually called from tr_verify_worker's thread)
void tr_torrent::VerifyMediator::on_verify_done(bool const aborted)
{
    if (time_started_.has_value())
    {
        auto const total_size = tor_->total_size();
        auto const duration_secs = tr_time() - *time_started_;
        tr_logAddDebugTor(
            tor_,
            fmt::format(
                "Verification is done. It took {} seconds to verify {} bytes ({} bytes per second)",
                duration_secs,
                total_size,
                total_size / (1 + duration_secs)));
    }

    tor_->set_verify_state(VerifyState::None);

    if (!aborted && !tor_->is_deleting_)
    {
        tor_->session->run_in_session_thread(
            // Do not capture the torrent pointer directly, or else we will crash if program
            // execution reaches this point while the session thread is about to free this torrent.
            [tor_id = tor_->id(), session = tor_->session]()
            {
                auto* const tor = session->torrents().get(tor_id);
                if (tor == nullptr || tor->is_deleting_)
                {
                    return;
                }

                for (tr_file_index_t file = 0, n_files = tor->file_count(); file < n_files; ++file)
                {
                    tor->update_file_path(file, {});
                }

                tor->recheck_completeness();
                tor->apply_auto_priorities();

                if (tor->verify_done_callback_)
                {
                    tor->verify_done_callback_(tor);
                }

                if (tor->start_when_stable_)
                {
                    tor->start(false, !tor->checked_pieces_.has_none());
                }
            });
    }
}

// ---

void tr_torrent::save_resume_file()
{
    if (!is_dirty())
    {
        return;
    }

    set_dirty(false);
    auto helper = ResumeHelper{ *this };
    tr_resume::save(this, helper);
}

void tr_torrent::stop_and_save_resume()
{
    auto const lock = unique_lock();

    stop_now();
    set_dirty();
    save_resume_file();
}

// --- Completeness

namespace
{
namespace completeness_helpers
{
[[nodiscard]] constexpr char const* get_completion_string(int type)
{
    switch (type)
    {
    case TR_PARTIAL_SEED:
        /* Translators: this is a minor point that's safe to skip over, but FYI:
           "Complete" and "Done" are specific, different terms in Transmission:
           "Complete" means we've downloaded every file in the torrent.
           "Done" means we're done downloading the files we wanted, but NOT all
           that exist */
        return "Done";

    case TR_SEED:
        return "Complete";

    default:
        return "Incomplete";
    }
}
} // namespace completeness_helpers
} // namespace

void tr_torrent::create_empty_files() const
{
    auto const base = current_dir();
    TR_ASSERT(!std::empty(base));
    if (!has_metainfo() || std::empty(base))
    {
        return;
    }

    auto const file_count = this->file_count();
    for (tr_file_index_t file_index = 0U; file_index < file_count; ++file_index)
    {
        if (file_size(file_index) != 0U || !file_is_wanted(file_index) || find_file(file_index))
        {
            continue;
        }

        // torrent contains a wanted zero-bytes file and that file isn't on disk yet.
        // We attempt to create that file.
        auto filename = tr_pathbuf{};
        auto const& subpath = file_subpath(file_index);
        filename.assign(base, '/', subpath);

        // create subfolders, if any
        tr_sys_dir_create(tr_sys_path_dirname(filename), TR_SYS_DIR_CREATE_PARENTS, 0777);

        // create the file
        if (auto const fd = tr_sys_file_open(filename, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE | TR_SYS_FILE_SEQUENTIAL, 0666);
            fd != TR_BAD_SYS_FILE)
        {
            tr_sys_file_close(fd);
        }
    }
}

void tr_torrent::recheck_completeness()
{
    using namespace completeness_helpers;

    auto const lock = unique_lock();

    needs_completeness_check_ = false;

    if (auto const new_completeness = completion_.status(); completeness_ != new_completeness)
    {
        bool const recent_change = bytes_downloaded_.during_this_session() != 0U;
        bool const was_running = is_running();

        if (new_completeness != TR_LEECH && was_running && session->shouldFullyVerifyCompleteTorrents())
        {
            tr_torrentVerify(this);
            return;
        }

        tr_logAddTraceTor(
            this,
            fmt::format(
                "State changed from {} to {}",
                get_completion_string(completeness_),
                get_completion_string(new_completeness)));
        tr_logAddInfoTor(
            this,
            fmt::format(
                "Completeness changed from {} to {}: haveValid={} left={}",
                get_completion_string(completeness_),
                get_completion_string(new_completeness),
                completion_.has_valid(),
                left_until_done()));

        completeness_ = new_completeness;

        auto defer_done_script = false;

        if (is_done())
        {
            session->local_data.close_torrent(id());

            if (recent_change)
            {
                // https://www.bittorrent.org/beps/bep_0003.html
                // ...and one using completed is sent when the download is complete.
                // No completed is sent if the file was complete when started.
                tr_announcerTorrentCompleted(this);
            }
            date_done_ = tr_time();

            if (current_dir() == incomplete_dir())
            {
                defer_done_script = current_dir() != download_dir();
                if (defer_done_script)
                {
                    script_on_done_pending_ = true;
                }

                // Queue the completion so the move and the done script run
                // one torrent at a time instead of all at once.
                session->enqueueDoneAction(id());
            }

            done_(this, recent_change);
        }

        session->onTorrentCompletenessChanged(id(), completeness_, was_running);

        set_dirty();
        mark_changed();

        if (is_done())
        {
            save_resume_file();

            if (!defer_done_script)
            {
                script_on_done_pending_ = true;
                session->enqueueDoneAction(id());
            }
        }
    }
}

// --- File DND

void tr_torrentSetFileDLs(tr_torrent* tor, tr_file_index_t const* files, tr_file_index_t n_files, bool wanted)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_files_wanted(files, n_files, wanted);
}

// ---

void tr_torrent::set_labels(labels_t const& new_labels)
{
    auto const lock = unique_lock();

    // dedupe while preserving the caller's order
    auto deduped = labels_t{};
    deduped.reserve(std::size(new_labels));
    for (auto const& label : new_labels)
    {
        if (std::ranges::find(deduped, label) == std::ranges::end(deduped))
        {
            deduped.push_back(label);
        }
    }
    deduped.shrink_to_fit();

    // Nothing changed: don't mark the torrent as dirty. `set_labels()` is
    // called for every torrent while loading it, and marking it dirty there
    // made the periodic saver rewrite every .resume file -- including the
    // ones of paused torrents that have nothing new to save.
    if (deduped == labels_)
    {
        return;
    }

    labels_ = std::move(deduped);
    set_dirty();
    mark_edited();
}

// ---

void tr_torrent::set_bandwidth_group(std::string_view group_name) noexcept
{
    group_name = tr_strv_strip(group_name);

    auto const lock = this->unique_lock();

    if (std::empty(group_name))
    {
        this->bandwidth_group_ = tr_interned_string{};
        this->bandwidth().set_parent(&this->session->top_bandwidth_);
    }
    else
    {
        this->bandwidth_group_ = group_name;
        this->bandwidth().set_parent(&this->session->getBandwidthGroup(group_name));
    }

    this->set_dirty();
}

// ---

tr_priority_t tr_torrentGetPriority(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->get_priority();
}

void tr_torrentSetPriority(tr_torrent* const tor, tr_priority_t const priority)
{
    tr_return_if_fail(tr_isTorrent(tor));
    tr_return_if_fail(tr_isPriority(priority));

    if (tor->bandwidth().get_priority() != priority)
    {
        tor->bandwidth().set_priority(priority);

        tor->set_dirty();
    }
}

// ---

void tr_torrentSetPeerLimit(tr_torrent* tor, uint16_t max_connected_peers)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_peer_limit(max_connected_peers);
}

uint16_t tr_torrentGetPeerLimit(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->peer_limit();
}

// ---

tr_block_span_t tr_torrent::block_span_for_file(tr_file_index_t const file) const noexcept
{
    auto const [begin_byte, end_byte] = byte_span_for_file(file);

    // N.B. If the last file in the torrent is 0 bytes, and the torrent size is a multiple of block size,
    // then the computed block index will be past-the-end. We handle this with std::min.
    auto const begin_block = std::min(byte_loc(begin_byte).block, block_count() - 1U);

    if (begin_byte >= end_byte) // 0-byte file
    {
        return { .begin = begin_block, .end = begin_block + 1 };
    }

    auto const final_block = byte_loc(end_byte - 1).block;
    auto const end_block = final_block + 1;
    return { .begin = begin_block, .end = end_block };
}

// ---

void tr_torrent::set_file_priorities(
    tr_file_index_t const* files,
    tr_file_index_t file_count,
    tr_priority_t priority,
    bool is_internal)
{
    if (!is_internal)
    {
        set_auto_priority(false);
    }

    auto const lock = unique_lock();

    if (file_priorities_.set(files, file_count, priority))
    {
        priority_changed_(this, files, file_count, priority);
        set_dirty();
        mark_changed();
    }
}

void tr_torrent::apply_auto_priorities()
{
    if (!auto_priority_ || session == nullptr || !has_metainfo())
    {
        return;
    }

    auto const n_files = file_count();
    if (n_files == 0U)
    {
        return;
    }

    auto candidates = std::vector<tr_file_index_t>{};
    candidates.reserve(n_files);
    for (tr_file_index_t i = 0; i < n_files; ++i)
    {
        if (file_is_wanted(i) && !has_file(i))
        {
            candidates.push_back(i);
        }
    }

    auto const sort = session->autoPrioritySort();
    if (sort == TR_AUTO_PRIORITY_SORT_NAME)
    {
        std::stable_sort(
            std::begin(candidates),
            std::end(candidates),
            [this](tr_file_index_t lhs, tr_file_index_t rhs)
            {
                auto const cmp = compare_file_paths(file_subpath(lhs), file_subpath(rhs));
                return cmp != 0 ? cmp < 0 : lhs < rhs;
            });
    }
    else if (sort == TR_AUTO_PRIORITY_SORT_SIZE)
    {
        std::stable_sort(
            std::begin(candidates),
            std::end(candidates),
            [this](tr_file_index_t lhs, tr_file_index_t rhs)
            {
                auto const lhs_size = file_size(lhs);
                auto const rhs_size = file_size(rhs);
                return lhs_size != rhs_size ? lhs_size < rhs_size : lhs < rhs;
            });
    }

    auto desired = std::vector<tr_priority_t>(n_files, TR_PRI_NORMAL);

    auto const n_candidates = std::size(candidates);
    auto n_high = size_t{ 0 };
    if (n_candidates > 1U)
    {
        // Split the sorted candidates into thirds. The first third gets high
        // priority, unless it is larger than the configured maximum.
        auto const n_first = (n_candidates + 2U) / 3U;
        n_high = std::min(n_first, session->autoPriorityMaxHigh());

        // When the first third is capped, its leftovers are merged with the
        // second and third parts, then split again into normal and low.
        auto const n_remaining = n_candidates - n_high;
        auto const n_normal = (n_remaining + 1U) / 2U;

        for (size_t i = 0; i < n_candidates; ++i)
        {
            desired[candidates[i]] = i < n_high ? TR_PRI_HIGH : i < n_high + n_normal ? TR_PRI_NORMAL : TR_PRI_LOW;
        }
    }
    // A single remaining file always keeps normal priority.

    auto low = std::vector<tr_file_index_t>{};
    auto normal = std::vector<tr_file_index_t>{};
    auto high = std::vector<tr_file_index_t>{};
    low.reserve(n_files);
    normal.reserve(n_files);
    high.reserve(n_high);

    for (tr_file_index_t i = 0; i < n_files; ++i)
    {
        switch (desired[i])
        {
        case TR_PRI_LOW:
            low.push_back(i);
            break;
        case TR_PRI_HIGH:
            high.push_back(i);
            break;
        case TR_PRI_NORMAL:
        default:
            normal.push_back(i);
            break;
        }
    }

    if (!std::empty(low))
    {
        set_file_priorities(std::data(low), static_cast<tr_file_index_t>(std::size(low)), TR_PRI_LOW, /*is_internal=*/true);
    }

    if (!std::empty(normal))
    {
        set_file_priorities(
            std::data(normal),
            static_cast<tr_file_index_t>(std::size(normal)),
            TR_PRI_NORMAL,
            /*is_internal=*/true);
    }

    if (!std::empty(high))
    {
        set_file_priorities(
            std::data(high),
            static_cast<tr_file_index_t>(std::size(high)),
            TR_PRI_HIGH,
            /*is_internal=*/true);
    }
}

// ---

bool tr_torrent::set_announce_list(std::string_view announce_list_str)
{
    auto ann = tr_announce_list{};
    return ann.parse(announce_list_str) && set_announce_list(std::move(ann));
}

bool tr_torrent::set_announce_list(tr_announce_list announce_list)
{
    auto const lock = unique_lock();

    auto& tgt = metainfo_.announce_list();

    tgt = std::move(announce_list);

    // save the changes
    auto save_error = tr_error{};
    auto filename = std::string{};
    if (has_metainfo())
    {
        filename = torrent_file();
        tgt.save(filename, &save_error);
    }
    else
    {
        filename = magnet_file();
        tr_file_save(filename, magnet(), &save_error);
    }

    on_announce_list_changed();

    if (save_error.has_value())
    {
        error().set_local_error(
            fmt::format(
                fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                fmt::arg("path", filename),
                fmt::arg("error", save_error.message()),
                fmt::arg("error_code", save_error.code())));
        return false;
    }

    return true;
}

void tr_torrent::on_announce_list_changed()
{
    // if we had a tracker-related error on this torrent,
    // and that tracker's been removed,
    // then clear the error
    if (auto const& error_url = error_.announce_url(); !std::empty(error_url))
    {
        auto const& ann = metainfo().announce_list();
        if (std::ranges::none_of(ann, [error_url](auto const& tracker) { return tracker.announce == error_url; }))
        {
            error_.clear();
        }
    }

    mark_edited();

    session->announcer_->resetTorrent(this);
}

void tr_torrent::on_tracker_response(tr_tracker_event const* event)
{
    switch (event->type)
    {
    case tr_tracker_event::Type::Peers:
        tr_logAddTraceTor(this, fmt::format("Got {} peers from tracker", std::size(event->pex)));
        tr_peerMgrOnAnnounce(this);
        tr_peerMgrAddPex(this, TR_PEER_FROM_TRACKER, std::data(event->pex), std::size(event->pex));
        break;

    case tr_tracker_event::Type::Counts:
        tr_peerMgrOnAnnounce(this);

        if (is_private() && (event->leechers == 0 || event->downloaders == 0))
        {
            swarm_is_all_upload_only_(this);
        }

        break;

    case tr_tracker_event::Type::Warning:
        tr_logAddWarnTor(
            this,
            fmt::format(
                fmt::runtime(_("Tracker warning: '{warning}' ({url})")),
                fmt::arg("warning", event->text),
                fmt::arg("url", tr_urlTrackerLogName(event->announce_url))));
        error_.set_tracker_warning(event->announce_url, event->text);
        break;

    case tr_tracker_event::Type::Error:
        error_.set_tracker_error(event->announce_url, event->text);
        break;

    case tr_tracker_event::Type::ErrorClear:
        error_.clear_if_tracker();
        break;
    }
}

bool tr_torrentSetTrackerList(tr_torrent* tor, std::string_view const txt)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->set_announce_list(txt);
}

std::string tr_torrentGetTrackerList(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->announce_list().to_string();
}

// ---

uint64_t tr_torrentGetBytesLeftToAllocate(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    uint64_t bytes_left = 0;

    for (tr_file_index_t i = 0, n = tor->file_count(); i < n; ++i)
    {
        if (auto const wanted = tor->files_wanted_.file_wanted(i); !wanted)
        {
            continue;
        }

        auto const length = tor->file_size(i);
        bytes_left += length;

        auto const found = tor->find_file(i);
        if (found)
        {
            bytes_left -= found->size;
        }
    }

    return bytes_left;
}

// ---

std::string_view tr_torrent::primary_mime_type() const
{
    return files().primary_mime_type();
}

// ---

void tr_torrent::on_file_completed(tr_file_index_t const file)
{
    /* close the file so that we can reopen in read-only mode as needed */
    session->local_data.close_file(id(), file);

    /* now that the file is complete and closed, we can start watching its
     * mtime timestamp for changes to know if we need to reverify pieces */
    file_mtimes_[file] = tr_time();

    /* if the torrent's current filename isn't the same as the one in the
     * metadata -- for example, if it had the ".part" suffix appended to
     * it until now -- then rename it to match the one in the metadata */
    update_file_path(file, true);

    if (verify_state_ == VerifyState::None)
    {
        apply_auto_priorities();
    }
}

void tr_torrent::on_piece_completed(tr_piece_index_t const piece)
{
    piece_completed_(this, piece);

    // bookkeeping
    set_needs_completeness_check();

    // if this piece completes any file, invoke the fileCompleted func for it
    for (auto [file, file_end] = fpm_.file_span_for_piece(piece); file < file_end; ++file)
    {
        if (has_file(file))
        {
            on_file_completed(file);
        }
    }
}

void tr_torrent::on_piece_failed(tr_piece_index_t const piece)
{
    tr_logAddWarnTor(this, fmt::format("Piece {}, which was just downloaded, failed its checksum test", piece));

    auto const n = piece_size(piece);
    bytes_corrupt_ += n;
    bytes_downloaded_.reduce(n);
    set_has_piece(piece, false);
    got_bad_piece_(this, piece);
}

void tr_torrent::on_block_received(tr_block_index_t const block)
{
    TR_ASSERT(session->am_in_session_thread());

    // Not one of this torrent's blocks.
    if (block >= block_count())
    {
        return;
    }

    if (has_block(block))
    {
        tr_logAddDebugTor(this, "we have this block already...");
        bytes_downloaded_.reduce(block_size(block));
        return;
    }

    set_dirty();

    completion_.add_block(block);

    auto const on_tested = make_piece_test_callback();

    auto const block_loc = this->block_loc(block);
    auto const first_piece = block_loc.piece;
    auto const last_piece = byte_loc(block_loc.byte + block_size(block) - 1).piece;
    for (auto piece = first_piece; piece <= last_piece; ++piece)
    {
        if (has_piece(piece))
        {
            session->local_data.test_piece(id(), piece, on_tested);
        }
    }
}

tr::LocalData::OnTest tr_torrent::make_piece_test_callback()
{
    return [session = this->session](
               tr_torrent_id_t tor_id,
               tr_piece_index_t piece,
               tr_error const& error,
               std::optional<tr_sha1_digest_t> hash)
    {
        session->run_in_session_thread(
            [session, tor_id, piece, error, hash = std::move(hash)]()
            {
                if (auto* const tor = session->torrents().get(tor_id); tor != nullptr)
                {
                    tor->on_piece_tested(piece, error, hash);
                }
            });
    };
}

void tr_torrent::on_piece_tested(
    tr_piece_index_t const piece,
    tr_error const& error,
    std::optional<tr_sha1_digest_t> const hash)
{
    TR_ASSERT(session->am_in_session_thread());

    if (error)
    {
        if (error.code() == ECANCELED)
        {
            return;
        }

        if (error.code() == EBUSY)
        {
            // A script holds the torrent's data lock right now. Test the piece
            // again once the lock is gone instead of reporting an error.
            pieces_pending_test_.insert(piece);
            return;
        }

        if (error.code() == ENOENT)
        {
            on_piece_failed(piece);
            return;
        }

        error_.set_local_error(
            fmt::format(
                fmt::runtime(_("Couldn't verify piece #{piece}: {error} ({error_code})")),
                fmt::arg("piece", piece),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return;
    }

    if (hash == piece_hash(piece))
    {
        on_piece_completed(piece);
    }
    else
    {
        on_piece_failed(piece);
    }
}

void tr_torrent::retry_pending_piece_tests()
{
    TR_ASSERT(session->am_in_session_thread());

    if (std::empty(pieces_pending_test_) || is_data_locked())
    {
        return;
    }

    auto const pending = std::exchange(pieces_pending_test_, std::set<tr_piece_index_t>{});
    auto const on_tested = make_piece_test_callback();
    for (auto const piece : pending)
    {
        session->local_data.test_piece(id(), piece, on_tested);
    }
}

// ---

std::string tr_torrentFindFile(tr_torrent const* tor, tr_file_index_t file_num)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const found = tor->find_file(file_num);
    return std::string{ found ? found->filename().sv() : ""sv };
}

void tr_torrent::set_download_dir(std::string_view path, bool is_new_torrent)
{
    download_dir_ = path;
    mark_edited();
    set_dirty();
    refresh_current_dir();

    if (is_new_torrent)
    {
        if (session->shouldFullyVerifyAddedTorrents() || !is_new_torrent_a_seed())
        {
            tr_torrentVerify(this);
        }
        else
        {
            completion_.set_has_all();
            recheck_completeness();
            date_done_ = date_added_; // Must be after recheck_completeness()
        }
    }
    else
    {
        if (error_.is_local_error() && !set_local_error_if_files_disappeared(this))
        {
            error_.clear();
        }

        if (is_done() && !all_wanted_files_in(path))
        {
            // The completion target changed (for example, to a directory with
            // enough free space) but the data is still in the staging
            // directory. Re-evaluate the completion move and the done script:
            // without this the torrent stays "finished" forever and the script
            // never runs.
            session->enqueueDoneAction(id());
        }
    }
}

void tr_torrent::set_incomplete_dir(std::string_view const dir)
{
    if (incomplete_dir_.sv() == dir)
    {
        return;
    }

    incomplete_dir_ = dir;
    mark_edited();
    set_dirty();
    refresh_current_dir();
    save_resume_file();

    if (is_done())
    {
        // The completion move target may now differ from the directory that
        // actually holds the data; let the done-action queue re-evaluate it.
        session->enqueueDoneAction(id());
    }
}

void tr_torrent::set_incomplete_dir(std::string_view const dir, bool const move_data, int volatile* const setme_state)
{
    // A completed torrent's data lives in download_dir, so there is no
    // incomplete data to move; just record the new staging directory.
    if (!move_data || is_done())
    {
        set_incomplete_dir(dir);
        if (setme_state != nullptr)
        {
            *setme_state = TR_LOC_DONE;
        }
        return;
    }

    if (setme_state != nullptr)
    {
        *setme_state = TR_LOC_MOVING;
    }

    auto const tor_id = id();

    session->run_in_session_thread(
        [session = this->session, tor_id, dir = std::string(dir), setme_state]() mutable
        {
            auto* const outer_tor = session->torrents().get(tor_id);
            if (outer_tor == nullptr)
            {
                return;
            }

            // Prefer the old incomplete directory; fall back to the directory
            // that currently holds the data.
            auto source = std::string{ outer_tor->incomplete_dir().sv() };
            if (std::empty(source) || !outer_tor->has_wanted_files_in(source))
            {
                source = std::string{ outer_tor->current_dir().sv() };
            }

            if (std::empty(source) || source == dir || !outer_tor->has_wanted_files_in(source))
            {
                outer_tor->set_incomplete_dir(dir);
                if (setme_state != nullptr)
                {
                    *setme_state = TR_LOC_DONE;
                }
                return;
            }

            auto const was_running = outer_tor->is_running();
            if (was_running)
            {
                outer_tor->stop_now();
            }

            // A staging move copies/renames a potentially large tree, so report
            // it as "moving" instead of leaving the torrent looking stopped.
            outer_tor->set_move_in_progress(true);
            session->verify_remove(outer_tor);

            session->local_data.move(
                tor_id,
                source,
                dir,
                std::string{ outer_tor->name() },
                /* move_partial_files = */ true,
                [session, tor_id, dir, was_running, setme_state](tr_torrent_id_t, tr_error const& error) mutable
                {
                    auto lock = session->unique_lock();
                    auto* const tor = session->torrents().get(tor_id);
                    if (tor == nullptr)
                    {
                        return;
                    }

                    tor->set_move_in_progress(false);

                    if (error)
                    {
                        tor->error().set_local_error(
                            fmt::format(
                                fmt::runtime(_("Couldn't move incomplete data to '{path}': {error} ({error_code})")),
                                fmt::arg("path", dir),
                                fmt::arg("error", error.message()),
                                fmt::arg("error_code", error.code())));
                        if (was_running)
                        {
                            tr_torrentStart(tor);
                        }
                        if (setme_state != nullptr)
                        {
                            *setme_state = TR_LOC_ERROR;
                        }
                        return;
                    }

                    tor->set_incomplete_dir(dir);
                    if (was_running)
                    {
                        tr_torrentStart(tor);
                    }
                    if (setme_state != nullptr)
                    {
                        *setme_state = TR_LOC_DONE;
                    }
                });
        });
}

bool tr_torrent::prefer_incomplete_dir_for_space()
{
    if (is_done() || std::empty(incomplete_dir()) || current_dir() == incomplete_dir() || current_dir() != download_dir())
    {
        return false;
    }

    if (!session->wouldViolateMinFreeSpaceIn(this, download_dir().sv()) ||
        session->wouldViolateMinFreeSpaceIn(this, incomplete_dir().sv()))
    {
        return false;
    }

    tr_logAddInfoTor(
        this,
        fmt::format(
            "Download dir '{}' is below its free-space floor; downloading incomplete data to '{}'",
            download_dir().sv(),
            incomplete_dir().sv()));
    current_dir_ = incomplete_dir();
    set_dirty();
    mark_changed();
    return true;
}

// decide whether we should be looking for files in downloadDir or incompleteDir
void tr_torrent::refresh_current_dir()
{
    auto dir = tr_interned_string{};

    if (std::empty(incomplete_dir()))
    {
        dir = download_dir();
    }
    else if (!has_metainfo()) // no files to find
    {
        dir = incomplete_dir();
    }
    else
    {
        auto const found = find_file(0);
        dir = found ? tr_interned_string{ found->base() } : incomplete_dir();
    }

    TR_ASSERT(!std::empty(dir));
    TR_ASSERT(dir == download_dir() || dir == incomplete_dir());

    current_dir_ = dir;
}

// --- RENAME

namespace
{
namespace rename_helpers
{
bool renameArgsAreValid(tr_torrent const* tor, std::string_view oldpath, std::string_view newname)
{
    if (std::empty(oldpath) || std::empty(newname) || newname == "."sv || newname == ".."sv || tr_strv_contains(newname, '/'))
    {
        return false;
    }

    auto const newpath = tr_strv_contains(oldpath, '/') ? tr_pathbuf{ tr_sys_path_dirname(oldpath), '/', newname } :
                                                          tr_pathbuf{ newname };

    if (newpath == oldpath)
    {
        return true;
    }

    auto const newpath_as_dir = tr_pathbuf{ newpath, '/' };
    auto const n_files = tor->file_count();

    for (tr_file_index_t i = 0; i < n_files; ++i)
    {
        auto const& name = tor->file_subpath(i);
        if (newpath == name || tr_strv_starts_with(name, newpath_as_dir))
        {
            return false;
        }
    }

    return true;
}

auto renameFindAffectedFiles(tr_torrent const* tor, std::string_view oldpath)
{
    auto indices = std::vector<tr_file_index_t>{};
    auto const oldpath_as_dir = tr_pathbuf{ oldpath, '/' };
    auto const n_files = tor->file_count();

    for (tr_file_index_t i = 0; i < n_files; ++i)
    {
        auto const& name = tor->file_subpath(i);
        if (name == oldpath || tr_strv_starts_with(name, oldpath_as_dir))
        {
            indices.push_back(i);
        }
    }

    return indices;
}

auto renamePath(tr_torrent const* tor, std::string_view oldpath, std::string_view newname)
{
    tr_error_code_t err = 0;

    // A torrent can be marked done while its data is still in the incomplete
    // directory, so look in all known locations instead of guessing one from
    // is_done(). A paused, newly-added torrent may not have any data on disk
    // yet, so a missing file is not an error: the metadata rename still needs
    // to be applied for when the data is downloaded later.
    auto src = tr_pathbuf{};
    auto const current_dir = tor->current_dir();
    auto const download_dir = tor->download_dir();
    auto const incomplete_dir = tor->incomplete_dir();

    for (auto const base : { current_dir.sv(), download_dir.sv(), incomplete_dir.sv() })
    {
        if (std::empty(base))
        {
            continue;
        }

        src.assign(base, '/', oldpath);

        if (!tr_sys_path_exists(src)) /* check for it as a partial */
        {
            src += tr_torrent_files::PartialFileSuffix;
        }

        if (tr_sys_path_exists(src))
        {
            break;
        }
    }

    if (tr_sys_path_exists(src))
    {
        auto const parent = tr_sys_path_dirname(src);
        auto const tgt = tr_strv_ends_with(src, tr_torrent_files::PartialFileSuffix) ?
            tr_pathbuf{ parent, '/', newname, tr_torrent_files::PartialFileSuffix } :
            tr_pathbuf{ parent, '/', newname };

        auto tmp = errno;
        bool const tgt_exists = tr_sys_path_exists(tgt);
        errno = tmp;

        if (!tgt_exists)
        {
            tmp = errno;

            if (auto error = tr_error{}; !tr_sys_path_rename(src, tgt, &error))
            {
                err = error.code();
            }

            errno = tmp;
        }
    }

    return err;
}

void renameTorrentFileString(tr_torrent* tor, std::string_view oldpath, std::string_view newname, tr_file_index_t file_index)
{
    auto name = std::string{};
    auto const subpath = std::string_view{ tor->file_subpath(file_index) };
    auto const oldpath_len = std::size(oldpath);

    if (!tr_strv_contains(oldpath, '/'))
    {
        if (oldpath_len >= std::size(subpath))
        {
            name = newname;
        }
        else
        {
            name = fmt::format("{:s}/{:s}"sv, newname, subpath.substr(oldpath_len + 1));
        }
    }
    else
    {
        auto const tmp = tr_sys_path_dirname(oldpath);

        if (std::empty(tmp))
        {
            return;
        }

        if (oldpath_len >= std::size(subpath))
        {
            name = fmt::format("{:s}/{:s}"sv, tmp, newname);
        }
        else
        {
            name = fmt::format("{:s}/{:s}/{:s}"sv, tmp, newname, subpath.substr(oldpath_len + 1));
        }
    }

    if (subpath != name)
    {
        tor->set_file_subpath(file_index, name);
    }
}

} // namespace rename_helpers
} // namespace

void tr_torrent::rename_path_in_session_thread(
    std::string_view const oldpath,
    std::string_view const newname,
    tr_torrent_rename_done_func const& callback)
{
    using namespace rename_helpers;

    tr_error_code_t error = 0;

    if (!renameArgsAreValid(this, oldpath, newname))
    {
        error = EINVAL;
    }
    else if (auto const file_indices = renameFindAffectedFiles(this, oldpath); std::empty(file_indices))
    {
        error = EINVAL;
    }
    else
    {
        error = renamePath(this, oldpath, newname);

        if (error == 0)
        {
            /* update tr_info.files */
            for (auto const& file_index : file_indices)
            {
                renameTorrentFileString(this, oldpath, newname, file_index);
            }

            /* update tr_info.name if user changed the toplevel */
            if (std::size(file_indices) == file_count() && !tr_strv_contains(oldpath, '/'))
            {
                set_name(newname);
            }

            mark_edited();
            set_dirty();
        }
    }

    mark_changed();

    if (callback != nullptr)
    {
        auto rename_error = tr_error{};
        if (error != 0)
        {
            rename_error.set_from_errno(error);
        }

        callback(id(), oldpath, newname, rename_error);
    }
}

void tr_torrent::rename_path(std::string_view oldpath, std::string_view newname, tr_torrent_rename_done_func&& callback)
{
    this->session->run_in_session_thread(
        [this, oldpath = std::string(oldpath), newname = std::string(newname), cb = std::move(callback)]
        { rename_path_in_session_thread(oldpath, newname, cb); });
}

void tr_torrentRenamePath(
    tr_torrent* tor,
    std::string_view const oldpath,
    std::string_view const newname,
    tr_torrent_rename_done_func callback)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->rename_path(oldpath, newname, std::move(callback));
}

// ---

void tr_torrentSetFilePriorities(
    tr_torrent* tor,
    tr_file_index_t const* files,
    tr_file_index_t file_count,
    tr_priority_t priority)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_file_priorities(files, file_count, priority);
}

bool tr_torrentHasMetadata(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->has_metainfo();
}

void tr_torrent::mark_edited()
{
    auto const now = tr_time();
    bump_date_edited(now);
    bump_date_changed(now);
}

void tr_torrent::mark_changed()
{
    this->bump_date_changed(tr_time());
}

void tr_torrent::set_piece_is_checked(tr_piece_index_t const piece, bool const passed)
{
    mark_changed();
    set_dirty();
    checked_pieces_.set(piece, passed);
}

// --- RESUME HELPER

tr_bitfield const& tr_torrent::ResumeHelper::checked_pieces() const noexcept
{
    return tor_.checked_pieces_;
}

void tr_torrent::ResumeHelper::load_checked_pieces(tr_bitfield const& checked, time_t const* mtimes /*file_count()*/)
{
    TR_ASSERT(std::size(checked) == tor_.piece_count());
    tor_.checked_pieces_ = checked;

    auto const n_files = tor_.file_count();
    tor_.file_mtimes_.resize(n_files);

    for (size_t file = 0; file < n_files; ++file)
    {
        auto const found = tor_.find_file(file);
        auto const mtime = found ? found->last_modified_at : 0;

        tor_.file_mtimes_[file] = mtime;

        // if a file has changed, mark its pieces as unchecked
        if (mtime == 0 || mtime != mtimes[file])
        {
            auto const [piece_begin, piece_end] = tor_.piece_span_for_file(file);
            tor_.checked_pieces_.unset_span(piece_begin, piece_end);
        }
    }
}

// ---

tr_bitfield const& tr_torrent::ResumeHelper::blocks() const noexcept
{
    return tor_.completion_.blocks();
}

void tr_torrent::ResumeHelper::load_blocks(tr_bitfield blocks)
{
    tor_.completion_.set_blocks(std::move(blocks));
}

// ---

time_t tr_torrent::ResumeHelper::date_active() const noexcept
{
    return tor_.date_active_;
}

// ---

time_t tr_torrent::ResumeHelper::date_added() const noexcept
{
    return tor_.date_added_;
}

void tr_torrent::ResumeHelper::load_date_added(time_t when) noexcept
{
    tor_.date_added_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::date_done() const noexcept
{
    return tor_.date_done_;
}

void tr_torrent::ResumeHelper::load_date_done(time_t when) noexcept
{
    tor_.date_done_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::seconds_downloading(time_t now) const noexcept
{
    return tor_.seconds_downloading(now);
}

void tr_torrent::ResumeHelper::load_seconds_downloading_before_current_start(time_t when) noexcept
{
    tor_.seconds_downloading_before_current_start_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::seconds_seeding(time_t now) const noexcept
{
    return tor_.seconds_seeding(now);
}

void tr_torrent::ResumeHelper::load_seconds_seeding_before_current_start(time_t when) noexcept
{
    tor_.seconds_seeding_before_current_start_ = when;
}

// ---

void tr_torrent::ResumeHelper::load_download_dir(std::string_view const dir) noexcept
{
    bool const is_current_dir = tor_.current_dir_ == tor_.download_dir_;
    tor_.download_dir_ = dir;
    if (is_current_dir)
    {
        tor_.current_dir_ = tor_.download_dir_;
    }
}

void tr_torrent::ResumeHelper::load_incomplete_dir(std::string_view const dir) noexcept
{
    bool const is_current_dir = tor_.current_dir_ == tor_.incomplete_dir_;
    tor_.incomplete_dir_ = dir;
    if (is_current_dir)
    {
        tor_.current_dir_ = tor_.incomplete_dir_;
    }
}

// ---

void tr_torrent::ResumeHelper::load_start_when_stable(bool const val) noexcept
{
    tor_.start_when_stable_ = val;
}

bool tr_torrent::ResumeHelper::start_when_stable() const noexcept
{
    return tor_.start_when_stable_;
}

// ---

std::vector<time_t> const& tr_torrent::ResumeHelper::file_mtimes() const noexcept
{
    return tor_.file_mtimes_;
}
