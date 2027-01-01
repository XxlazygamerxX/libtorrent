/*

Copyright (c) 2003, 2009, 2011, 2013-2022, Arvid Norberg
Copyright (c) 2003, Daniel Wallin
Copyright (c) 2016, 2018, Alden Torres
Copyright (c) 2018-2019, Steven Siloti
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

#ifndef TORRENT_RAM_STORAGE_HPP_INCLUDED
#define TORRENT_RAM_STORAGE_HPP_INCLUDED

#include "libtorrent/config.hpp"

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE

#include <chrono>
#include <unordered_map>
#include <mutex>
#include <condition_variable>

#include "libtorrent/mmap_storage.hpp"

namespace libtorrent {

namespace aux {
	struct session_settings;
	struct file_view_pool;
}

struct TORRENT_EXTRA_EXPORT ram_storage
    : public mmap_storage
{
public:
	struct cached_piece
	{
		std::vector<char> data;
		std::vector<bool> received_blocks;

		int blocks_received = 0;
		bool completion_logged = false;

		// When the last block arrived. The GC leaves a piece alone for a
		// few seconds after this so its hash job can run first.
		std::chrono::steady_clock::time_point completed_at{};
	};

    ram_storage(storage_params const&, aux::file_view_pool&);
	bool read_ram_piece(piece_index_t piece,int offset,span<char> buffer);
	void dump_cache_state() const;
	std::vector<piece_index_t> garbage_collect(
		piece_index_t keep_from = piece_index_t{0},
		piece_index_t keep_to = piece_index_t{0},
		std::vector<piece_index_t> const& pinned = {},
		bool clear_all = false
	);
	bool have_ram_piece(piece_index_t piece) const;
	bool wait_ram_piece(
    piece_index_t const piece,
    int const timeout_ms);
	int read(settings_interface const&, span<char> bufs
		, piece_index_t piece, int offset, aux::open_mode_t mode
		, disk_job_flags_t flags
		, storage_error&) override;
	int write(settings_interface const&, span<char> bufs
		, piece_index_t piece, int offset, aux::open_mode_t mode
		, disk_job_flags_t flags
		, storage_error&) override;
	int hash(settings_interface const&, hasher& ph, std::ptrdiff_t len
		, piece_index_t piece, int offset, aux::open_mode_t mode
		, disk_job_flags_t flags, storage_error&)override;
	int hash2(settings_interface const&, hasher256& ph, std::ptrdiff_t len
		, piece_index_t piece, int offset, aux::open_mode_t mode
		, disk_job_flags_t flags, storage_error&)override;

private:
	std::unordered_map<piece_index_t, cached_piece> m_piece_cache;
	mutable std::mutex m_cache_mutex;
	mutable std::condition_variable m_cache_cv;   // add this
};

}

#endif // TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE

#endif // TORRENT_RAM_STORAGE_HPP_INCLUDED