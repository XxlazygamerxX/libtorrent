/*

Copyright (c) 2003-2009, 2011, 2013-2022, Arvid Norberg
Copyright (c) 2003, Daniel Wallin
Copyright (c) 2016, Vladimir Golovnev
Copyright (c) 2017, Alden Torres
Copyright (c) 2017, 2019, Steven Siloti
Copyright (c) 2018, d-komarov
Copyright (c) 2026-2027, Synora contributors
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in
      the documentation and/or other materials provided with the distribution.
    * Neither the name of the author nor the names of its
      contributors may be used to endorse or promote products derived
      from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

*/

#include "libtorrent/ram_storage.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace libtorrent {

namespace {

// ---------------- settings ----------------

// Set to false to silence all logging (much faster, especially on Windows).
constexpr bool verbose_logging = true;

// libtorrent downloads pieces in 16 KiB blocks.
constexpr int block_size = 16 * 1024;

// How long hash()/hash2() wait for the last block of a piece to land.
constexpr std::chrono::milliseconds hash_wait_timeout{5000};

// How long read() waits for a piece that is still being downloaded.
// This blocks a disk thread, so keep it short.
constexpr std::chrono::milliseconds read_wait_timeout{2000};

// A completed piece is not garbage collected for this long. libtorrent
// hashes a piece right after it completes; if the GC removed it first,
// hash() would fail, libtorrent would raise a disk error and pause the
// whole torrent.
constexpr std::chrono::seconds gc_grace_period{10};

// ---------------- small helpers ----------------

int idx(piece_index_t const piece)
{
    return static_cast<int>(piece);
}

std::string timestamp()
{
    using namespace std::chrono;

    auto const now = system_clock::now();
    auto const ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

    std::time_t const t = system_clock::to_time_t(now);

    std::tm local_time{};
#ifdef _WIN32
    localtime_s(&local_time, &t);
#else
    localtime_r(&t, &local_time);
#endif

    std::ostringstream out;
    out << std::put_time(&local_time, "%H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << ms.count();
    return out.str();
}

// Builds the whole line first and prints it in one go, so lines from
// different threads don't get mixed together. Never call this while
// holding m_cache_mutex if you can avoid it: console output is slow.
void log_line(std::string const& message)
{
    if (!verbose_logging) return;
    std::string const line = "[" + timestamp() + "] " + message + "\n";
    std::cout << line << std::flush;
}

void set_error(storage_error& error, boost::system::errc::errc_t code, operation_t op)
{
    error.ec = error_code(code, generic_category());
    error.operation = op;
}

// A piece is complete once every block has been received.
// Works with any cache entry that has blocks_received and received_blocks.
template <typename Entry>
bool is_complete(Entry const& entry)
{
    return entry.blocks_received == static_cast<int>(entry.received_blocks.size());
}

enum class wait_result { ok, missing, timed_out };

// Waits (up to `timeout`) for a piece to become complete.
// The caller must already hold `lock`. The lock is released while waiting,
// so the map can change; that is why the piece is looked up again afterwards.
//
// Returns a pointer to the cache entry on success, nullptr otherwise.
// The pointer is only valid while the caller keeps holding the lock.
//
// A piece with no cache entry is NOT waited for. It is either not started
// yet or already garbage collected, so waiting would just burn the timeout.
template <typename Map>
typename Map::mapped_type* wait_for_complete(
    Map& cache_map,
    std::condition_variable& cv,
    std::unique_lock<std::mutex>& lock,
    piece_index_t const piece,
    std::chrono::milliseconds const timeout,
    wait_result& result)
{
    if (cache_map.find(piece) == cache_map.end())
    {
        result = wait_result::missing;
        return nullptr;
    }

    // Wake up when the piece completes, or when it gets removed.
    cv.wait_for(lock, timeout, [&] {
        auto const found = cache_map.find(piece);
        return found == cache_map.end() || is_complete(found->second);
    });

    auto const it = cache_map.find(piece);

    if (it == cache_map.end())
    {
        result = wait_result::missing;
        return nullptr;
    }

    if (!is_complete(it->second))
    {
        result = wait_result::timed_out;
        return nullptr;
    }

    result = wait_result::ok;
    return &it->second;
}

// Shared by hash() and hash2(): waits for the piece, validates the range,
// and returns a pointer to the bytes to hash (or nullptr with `error` set).
// The caller must keep holding `lock` while it uses the returned pointer.
template <typename Map>
char const* find_piece_data(
    Map& cache_map,
    std::condition_variable& cv,
    std::unique_lock<std::mutex>& lock,
    piece_index_t const piece,
    int const offset,
    std::ptrdiff_t const len,
    char const* const who,
    storage_error& error)
{
    wait_result result;
    auto* cache = wait_for_complete(cache_map, cv, lock, piece, hash_wait_timeout, result);

    if (!cache)
    {
        if (result == wait_result::missing)
        {
            log_line(std::string("[") + who + "] MISS piece=" + std::to_string(idx(piece)));
            set_error(error, boost::system::errc::no_such_file_or_directory,
                operation_t::file_read);
        }
        else
        {
            log_line(std::string("[") + who + "] TIMED OUT piece=" + std::to_string(idx(piece)));
            set_error(error, boost::system::errc::resource_unavailable_try_again,
                operation_t::file_read);
        }
        return nullptr;
    }

    if (offset < 0 || len < 0
        || static_cast<std::size_t>(offset) + static_cast<std::size_t>(len)
            > cache->data.size())
    {
        log_line(std::string("[") + who + "] OUT OF BOUNDS piece=" + std::to_string(idx(piece)));
        set_error(error, boost::system::errc::invalid_argument, operation_t::file_read);
        return nullptr;
    }

    return cache->data.data() + offset;
}

} // anonymous namespace

// ---------------- constructor ----------------

ram_storage::ram_storage(
    storage_params const& params,
    aux::file_view_pool& pool)
    : mmap_storage(params, pool)
{
    std::ostringstream out;
    out << "[RAM_LIBTORRENT] ram_storage constructed @ " << this;
    log_line(out.str());
}

// ---------------- garbage collection (range-based) ----------------

// Removes pieces outside [keep_from, keep_to] that are not pinned.
// Incomplete pieces are left alone unless clear_all is true, because
// deleting a piece that is still downloading makes it impossible to finish.
//
// A complete piece is only removed after gc_grace_period, so its hash job
// has run by then (see the constant above).
std::vector<piece_index_t> ram_storage::garbage_collect(
    piece_index_t keep_from,
    piece_index_t keep_to,
    std::vector<piece_index_t> const& pinned,
    bool clear_all)
{
    std::vector<piece_index_t> removed_pieces;

    auto const old_enough =
        std::chrono::steady_clock::now() - gc_grace_period;

    {
        std::lock_guard<std::mutex> lock(m_cache_mutex);

        for (auto it = m_piece_cache.begin(); it != m_piece_cache.end(); )
        {
            piece_index_t const piece = it->first;

            bool const in_window = piece >= keep_from && piece <= keep_to;

            bool const is_pinned =
                std::find(pinned.begin(), pinned.end(), piece) != pinned.end();

            // Never erase an incomplete piece: libtorrent may still have a
            // pending write or hash operation for it, even during clear_all.
            //
            // Also preserve recently completed pieces until the hash grace period
            // has elapsed, including during clear_all.
            bool const complete = is_complete(it->second);

            bool const hash_safe =
                complete && it->second.completed_at <= old_enough;

            bool const removable =
                hash_safe
                && (clear_all || (!in_window && !is_pinned));

            if (removable)
            {
                removed_pieces.push_back(piece);
                it = m_piece_cache.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    if (!removed_pieces.empty())
    {
        // Wake anyone waiting on a piece we just removed, so they
        // fail right away instead of sitting out the full timeout.
        m_cache_cv.notify_all();

        for (auto const piece : removed_pieces)
            log_line("[GC] Removing piece " + std::to_string(idx(piece)));

        log_line("[GC] Removed " + std::to_string(removed_pieces.size()) + " pieces");

        dump_cache_state();
    }

    return removed_pieces;
}

// ---------------- have ram piece ----------------

bool ram_storage::have_ram_piece(piece_index_t piece) const
{
    std::lock_guard<std::mutex> lock(m_cache_mutex);

    auto const it = m_piece_cache.find(piece);
    return it != m_piece_cache.end() && is_complete(it->second);
}


 // ---------------- wait ram piece ----------------

// Waits until the requested piece is complete in RAM.
// Unlike have_ram_piece(), this blocks until the piece is ready
// or the timeout expires.
//
// A piece may not have a cache entry yet. In that case, keep
// waiting rather than returning immediately.
//
// Returns true if the piece is complete, false on timeout.
bool ram_storage::wait_ram_piece(
    piece_index_t const piece,
    int const timeout_ms)
{
    if (timeout_ms < 0)
        return false;

    std::unique_lock<std::mutex> lock(m_cache_mutex);

    return m_cache_cv.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [&]
        {
            auto const it = m_piece_cache.find(piece);

            return it != m_piece_cache.end()
                && is_complete(it->second);
        }
    );
}


// ---------------- read ----------------

// Reads from RAM. If the piece exists but is still downloading, this waits
// (up to read_wait_timeout) for it to finish instead of failing.
// If the piece has no cache entry at all, it fails immediately.
int ram_storage::read(
    settings_interface const& sett,
    span<char> buffer,
    piece_index_t const piece,
    int const offset,
    aux::open_mode_t const mode,
    disk_job_flags_t const flags,
    storage_error& error)
{
    std::string problem;

    {
        std::unique_lock<std::mutex> lock(m_cache_mutex);

        wait_result result;
        auto* cache = wait_for_complete(
            m_piece_cache, m_cache_cv, lock, piece, read_wait_timeout, result);

        if (!cache)
        {
            if (result == wait_result::missing)
            {
                problem = "[RAM_READ_MISS]";
                set_error(error, boost::system::errc::no_such_file_or_directory,
                    operation_t::file_read);
            }
            else
            {
                problem = "[RAM_READ_TIMEOUT]";
                set_error(error, boost::system::errc::resource_unavailable_try_again,
                    operation_t::file_read);
            }
        }
        else if (offset < 0
            || static_cast<std::size_t>(offset) + buffer.size() > cache->data.size())
        {
            problem = "[RAM_READ_OOB] piece_size=" + std::to_string(cache->data.size());
            set_error(error, boost::system::errc::invalid_argument,
                operation_t::file_read);
        }
        else
        {
            std::memcpy(
                buffer.data(),
                cache->data.data() + offset,
                static_cast<std::size_t>(buffer.size()));

            return static_cast<int>(buffer.size());
        }
    }

    // Lock is released here, so logging can't stall other threads.
    log_line(problem
        + " piece=" + std::to_string(idx(piece))
        + " offset=" + std::to_string(offset)
        + " size=" + std::to_string(buffer.size()));

    return -1;
}

// ---------------- RAM STATE ----------------

void ram_storage::dump_cache_state() const
{
    std::size_t total_bytes = 0;
    std::size_t complete_pieces = 0;
    std::size_t incomplete_pieces = 0;
    std::size_t piece_count = 0;

    {
        std::lock_guard<std::mutex> lock(m_cache_mutex);

        piece_count = m_piece_cache.size();

        for (auto const& entry : m_piece_cache)
        {
            total_bytes += entry.second.data.size();

            if (is_complete(entry.second))
                ++complete_pieces;
            else
                ++incomplete_pieces;
        }
    }

    std::ostringstream out;
    out << "[RAM_STATE]"
        << " pieces=" << piece_count
        << " complete=" << complete_pieces
        << " incomplete=" << incomplete_pieces
        << " memory=" << total_bytes / 1024.0 / 1024.0 << " MiB";
    log_line(out.str());
}

// ---------------- read_ram_piece ----------------

// Non-waiting read: returns false right away if the piece is missing,
// incomplete, or the range is out of bounds.
bool ram_storage::read_ram_piece(
    piece_index_t const piece,
    int const offset,
    span<char> buffer)
{
    std::lock_guard<std::mutex> lock(m_cache_mutex);

    auto const it = m_piece_cache.find(piece);

    if (it == m_piece_cache.end())
        return false;

    auto const& cache = it->second;

    if (!is_complete(cache))
        return false;

    if (offset < 0
        || static_cast<std::size_t>(offset) + buffer.size() > cache.data.size())
        return false;

    std::memcpy(
        buffer.data(),
        cache.data.data() + offset,
        static_cast<std::size_t>(buffer.size()));

    return true;
}

// ---------------- write ----------------

int ram_storage::write(
    settings_interface const& sett,
    span<char> buffer,
    piece_index_t const piece,
    int const offset,
    aux::open_mode_t const mode,
    disk_job_flags_t const flags,
    storage_error& error)
{
    int const piece_size = files().piece_size(piece);
    bool piece_just_completed = false;
    bool out_of_bounds = false;

    {
        std::lock_guard<std::mutex> lock(m_cache_mutex);
        auto& cache = m_piece_cache[piece];

        // First write for this piece: allocate the buffer and block flags.
        if (cache.data.empty())
        {
            cache.data.resize(static_cast<std::size_t>(piece_size));

            int const block_count = (piece_size + block_size - 1) / block_size;

            cache.received_blocks.assign(block_count, false);
            cache.blocks_received = 0;
            cache.completion_logged = false;
        }

        if (offset < 0
            || buffer.size() == 0
            || static_cast<std::size_t>(offset) + buffer.size() > cache.data.size())
        {
            out_of_bounds = true;
        }
        else
        {
            int const first_block = offset / block_size;
            int const last_block =
                std::min(
                    (offset + static_cast<int>(buffer.size()) - 1) / block_size,
                    static_cast<int>(cache.received_blocks.size()) - 1);

            bool all_received = true;
            bool any_received = false;

            for (int i = first_block; i <= last_block; ++i)
            {
                if (cache.received_blocks[i]) any_received = true;
                else all_received = false;
            }

            // A block can legitimately arrive twice (duplicate requests,
            // late data from a cancelled peer). Never reset the piece for
            // that: wiping received_blocks on a piece that is already
            // complete makes the pending hash() wait until it times out,
            // which libtorrent reports as a disk error and pauses the torrent.
            bool const identical_duplicate = all_received
                && std::memcmp(
                    cache.data.data() + offset,
                    buffer.data(),
                    static_cast<std::size_t>(buffer.size())) == 0;

            if (!identical_duplicate)
            {
                // New data, or different bytes for blocks we already have
                // (libtorrent re-downloading a piece after a failed hash).
                std::memcpy(
                    cache.data.data() + offset,
                    buffer.data(),
                    static_cast<std::size_t>(buffer.size()));

                for (int i = first_block; i <= last_block; ++i)
                {
                    if (!cache.received_blocks[i])
                    {
                        cache.received_blocks[i] = true;
                        ++cache.blocks_received;
                    }
                }

                // Overwritten data: restart the GC grace period so the
                // piece can't be removed before it is hashed again.
                if (any_received)
                    cache.completed_at = std::chrono::steady_clock::now();
            }

            if (is_complete(cache) && !cache.completion_logged)
            {
                cache.completion_logged = true;
                cache.completed_at = std::chrono::steady_clock::now();
                piece_just_completed = true;
            }
        }
    }

    if (out_of_bounds)
    {
        log_line("[RAM_WRITE_ERROR] piece=" + std::to_string(idx(piece))
            + " offset=" + std::to_string(offset)
            + " size=" + std::to_string(buffer.size())
            + " piece_size=" + std::to_string(piece_size));

        set_error(error, boost::system::errc::invalid_argument, operation_t::file_write);
        return -1;
    }

    if (piece_just_completed)
    {
        // Wakes up hash()/hash2() and read() calls waiting on this piece.
        m_cache_cv.notify_all();

        log_line("[RAM_PIECE_COMPLETE] piece=" + std::to_string(idx(piece)));
        dump_cache_state();
    }

    return static_cast<int>(buffer.size());
}

// ---------------- hash ----------------

int ram_storage::hash(
    settings_interface const&,
    hasher& ph,
    std::ptrdiff_t const len,
    piece_index_t const piece,
    int const offset,
    aux::open_mode_t const,
    disk_job_flags_t const,
    storage_error& error)
{
    // libtorrent can queue the hash job slightly before the last write()
    // has run, so find_piece_data() waits briefly for the piece to complete.
    std::unique_lock<std::mutex> lock(m_cache_mutex);

    char const* data = find_piece_data(
        m_piece_cache, m_cache_cv, lock, piece, offset, len, "RAM_HASH", error);

    if (!data)
        return -1;

    ph.update(span<char const>(data, static_cast<std::size_t>(len)));

    return static_cast<int>(len);
}

// ---------------- hash2 ----------------

int ram_storage::hash2(
    settings_interface const&,
    hasher256& ph,
    std::ptrdiff_t const len,
    piece_index_t const piece,
    int const offset,
    aux::open_mode_t const,
    disk_job_flags_t const,
    storage_error& error)
{
    std::unique_lock<std::mutex> lock(m_cache_mutex);

    char const* data = find_piece_data(
        m_piece_cache, m_cache_cv, lock, piece, offset, len, "RAM_HASH2", error);

    if (!data)
        return -1;

    ph.update(
        span<byte const>(
            reinterpret_cast<byte const*>(data),
            static_cast<std::size_t>(len)));

    return static_cast<int>(len);
}

} // namespace libtorrent