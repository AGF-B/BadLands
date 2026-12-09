// SPDX-License-Identifier: GPL-3.0-only
//
// Copyright (C) 2026 Alexandre Boissiere
// This file is part of the BadLands operating system.
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, version 3.
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
// without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with this program.
// If not, see <https://www.gnu.org/licenses/>.

#include <cstddef>
#include <cstdint>

#include <atomic>
#include <bit>
#include <type_traits>

#include <shared/Response.hpp>

#include <kern/math.hpp>

#include <log/Log.hpp>
#include <mm/Utils.hpp>
#include <screen/Text.hpp>

// =====================================================================================
// Design, invariants and proof
// =====================================================================================
//
// Design inspired by the Linux kernel's lockless printk ring buffer
// (kernel/printk/printk_ringbuffer.c, by John Ogness, Linux 5.10), simplified:
// descriptors have two states (RESERVED, VALID) where Linux has four (reserved,
// committed, finalized, reusable), and a committed record cannot be extended.
// Independent implementation. The writer protocol and the reader's copy safety are
// formally proven in Lean 4 (proof/Ringbuffer) for any number of threads and any ring
// sizes, under the assumptions A1-A5 listed below.
//
// Two rings (N = EntriesRing::ENTRIES_COUNT, M = DataRing::MAX_DATA):
//  - EntriesRing: N descriptors. Slot k holds a 63-bit id X with X % N == k, a
//    RESERVED/VALID bit, and a DataInfo (index, size) locating the record's block.
//    EntriesRing::head is the next id to hand out; EntriesRing::tail is the oldest id
//    that may still be readable.
//  - DataRing: M bytes of variable-size blocks. A block starts with an owner header
//    (the descriptor id), then the payload. A block that would cross the end of the
//    ring is placed at the start of the next lap; the bytes up to the end of the lap
//    belong to it (padding) and the owner header is written at both places.
//    Positions are logical and 32-bit; the physical offset is position % M.
//
// Writer (AddLogEntry):
//   1. AcquireNewEntry: win id X with a CAS on EntriesRing::head, after checking that
//      slot X % N still holds the committed record X - N and releasing its data. Then
//      stamp the slot: CAS {X - N, VALID} -> {X, RESERVED}.
//   2. AcquireDataSpace: release data up to one lap behind the new block's end, win
//      [begin, end) with a CAS on DataRing::head, write the owner header(s) and
//      data_info.
//   3. Copy the payload, then Commit: CAS {X, RESERVED} -> {X, VALID}.
//   If step 2 fails, the record is committed without data (SetUnused + Commit).
// Data is reclaimed by moving DataRing::tail forward block by block (TryReleaseData):
// a block may only be passed if its owner descriptor is VALID and points back at it.
//
// -------------------------------------------------------------------------------------
// Invariants. Machine-checked in proof/Ringbuffer (Lean 4): the field of RB.Inv or the
// per-thread predicate of RB.LocalInv is given in brackets.
// -------------------------------------------------------------------------------------
// Ids and positions below are the true unbounded values (see A1, A2). T/H are
// DataRing::tail/head, "head" is EntriesRing::head.
//
//  E1 [etail_lo, etail_hi]  max(0, head - N) <= EntriesRing::tail <= head.
//  E2 [slot_mod]            slot k only ever holds ids X with X % N == k.
//  E3 [slot_lt, slot_cur]   slot k holds an id X < head with head <= X + N (the
//                           latest id handed out for k), except while the writer that
//                           won X + N has not stamped the slot yet.
//  E4 [res_held]            a RESERVED slot belongs to a writer between its stamp and
//                           its commit.
//  E5 [unique]              each id won on the head belongs to exactly one writer.
//  E6 [valid_ne_noData, valid_block]
//                           a VALID slot holds INFO_UNUSED or the block it owns, never
//                           INFO_NO_DATA.
//  D1 [T_le_H, H_le]        T <= H <= T + M.
//  D2 [reg_bounds, reg_disj, reg_chain, tail_bd]
//                           the blocks allocated so far tile [0, H) without overlap,
//                           and T is a block boundary.
//  D3 [reg_own_lt, reg_own_inj]
//                           a descriptor owns at most one block.
//  R1 [live_owner]          the owner of an unreleased block (start >= T) has not been
//                           recycled: it is RESERVED by its writer, or VALID and still
//                           points at that block.
//  W1 [LocalInv .stamp, SlotFree]
//                           a writer about to stamp X sees slot X % N = {X - N, VALID},
//                           that record's data already released (end <= T), and
//                           head <= X + N: the head cannot lap an unstamped id.
//  W2 [LocalInv .write]     a writer's block stays unreleased (start >= T) until it
//                           commits, and its slot stays {X, RESERVED} (Held).
//
// Consequences (proof/Ringbuffer/Theorems.lean):
//  S1 stamp_never_fails        the stamp CAS in AcquireNewEntry cannot fail.
//  S2 commit_never_fails, failCommit_never_fails
//                              both Commit calls succeed.
//  S3 tail_never_passes_writer DataRing::tail never moves past a block being written.
//  S4 writer_exclusive, writers_exclusive
//                              the bytes a writer owns never share a physical offset
//                              with any other unreleased block (another writer's too).
//  S5 recycle_after_release    a descriptor is only re-stamped once its data is released.
//  S6 quiescent_reserve_ok, quiescent_blocks_committed
//                              once every writer is idle, the next writer's checks pass:
//                              the log cannot stall forever.
// Reader (proof/Ringbuffer/Reader.lean). ReadEntries writes no shared state, so these are
// statements about the writers' execution between the reader's snapshot of a slot
// showing {X, VALID, (p, len)} and its tail check after the copy seeing T <= p:
//  R2 reader_copy_clean        in every state in between, no writer owns a byte with the
//                              same physical offset as a byte of [p, p + len): nobody
//                              wrote what the reader copied.
//  R3 reader_owner_done        no thread owns X any more after the snapshot: all of X's
//                              writes came before it.
//  R4 reader_inconsistent      a slot that does not hold an id already handed out holds
//                              that id - N (not stamped yet) or a newer id (recycled),
//                              which is what IsOlderId tells apart.
// Arithmetic (proof/Ringbuffer/Arith.lean):
//  dataLimitReached_eq   the 32-bit DataLimitReached equals the unbounded comparison
//                        under A2.
//  regionEnd_bounds      GetEndOfDataRegion returns an end in (begin, begin + 2 * size].
//  sameWrap_iff          AreInSameWrap(begin, end - 1) matches the placement decision;
//  old_check_wrong       the original AreInSameWrap(begin, end) did not.
//  payload_in_block      header + payload lie inside the block and inside one lap.
//
// Assumptions (outside the proof):
//  A1 ids never wrap (2^63 records).
//  A2 no thread acts on a data position read more than 2^32 - M bytes of log traffic
//     earlier (ABA on the 32-bit positions).
//  A3 the proof assumes sequential consistency. The C++ code gets the orderings it
//     needs from these acquire/release pairs:
//      [M1] seqlock: data_info release stores / acquire loads in GetEntry, so a
//           snapshot whose id did not change has the data_info of that id.
//      [M2] Commit (seq_cst CAS, so release) -> acquire load of logical_id in GetEntry:
//           a VALID snapshot sees the committed data_info.
//      [M3] payload writes -> Commit -> walker's acquire (GetEntry) -> tail CAS
//           (seq_cst) -> acquire loads of DataRing::tail in ReleaseData -> the next
//           writer's writes to the same bytes.
//      [M4] all head/tail CASes are seq_cst.
//      [M5] data ring bytes (owner headers, payload words) are written with release
//           stores and read by ReadPayload with acquire loads. A reader whose copy sees
//           a byte of a later writer therefore also sees, in IsUnreleased, the tail that
//           writer saw past the reader's block, and discards the copy (R2 needs this).
//  A4 the model takes GetEntry as an atomic snapshot. This holds because a slot's
//     logical_id never takes the same value twice (ids only grow; Setup gives slot k
//     the id k - N).
//  A5 the model treats the owner header read by TryReleaseData as an arbitrary value:
//     only the descriptor check decides, so stale headers are harmless.
//  Not proven: progress under contention. A writer can be lapped and fail, and a reader
//  slower than the writers keeps getting lapped (RESYNC). R2-R4 cover what ReadEntries
//  returns, not how much of the log it manages to read. Note that VALID does not imply
//  the data is still there (blocks can be released out of id order), which is why
//  ReadEntries checks T <= index after copying.

namespace {
    static constexpr bool ENABLE_LOG = true;

    struct LogicalID {
        static constexpr uint64_t SLOT_MASK   = 0x7FFFFFFFFFFFFFFF;
        static constexpr uint64_t STATUS_MASK = 0x8000000000000000;
        static constexpr uint64_t STATUS_SHIFT = 63;
        
        std::atomic<uint64_t> value;

        constexpr LogicalID() : value{ 0 } {
            static_assert(decltype(value)::is_always_lock_free);
            static_assert(sizeof(LogicalID) == sizeof(uint64_t));
        }

        constexpr LogicalID(const LogicalID& other) : value{other.value.load(std::memory_order_relaxed)} { }

        static constexpr uint64_t ExtractSlot(uint64_t v) {
            return v & SLOT_MASK;
        }

        static constexpr uint64_t ExtractStatus(uint64_t v) {
            return (v & STATUS_MASK) >> STATUS_SHIFT;
        }

        static constexpr uint64_t Build(uint64_t slot, uint64_t status) {
            return ((status << STATUS_SHIFT) & STATUS_MASK) | (slot & SLOT_MASK);
        }
    };

    struct alignas(8) DataInfo {
        uint32_t index;
        uint32_t size;

        constexpr DataInfo() : index{0}, size{0} { }
        constexpr DataInfo(uint32_t index, uint32_t size) : index{index}, size{size} { }

        constexpr bool operator==(const DataInfo& other) const {
            return index == other.index && size == other.size;
        }

        constexpr uint32_t end() const {
            return index + size;
        }
    };

    struct Entry {
        static constexpr uint64_t ENTRY_VALID    = 0;
        static constexpr uint64_t ENTRY_RESERVED = 1;
        static constexpr uint64_t ENTRY_INCONSISTENT = 2;
        static constexpr uint64_t ENTRY_UNUSED = 3;

        LogicalID logical_id;

        std::atomic<DataInfo> data_info;

        static constexpr uint32_t SIZE_UNUSED = 0;
        static constexpr uint32_t INDEX_UNUSED = 0;
        static constexpr DataInfo INFO_UNUSED = DataInfo(INDEX_UNUSED, SIZE_UNUSED);

        constexpr Entry() : logical_id{}, data_info{} {
            static_assert(sizeof(Entry) == sizeof(LogicalID) + 2 * sizeof(uint32_t));

            static_assert(std::is_trivially_copyable_v<DataInfo>);
            static_assert(std::has_unique_object_representations_v<DataInfo>);
            static_assert(decltype(data_info)::is_always_lock_free);
        }

        constexpr Entry(const Entry& other)
            : logical_id{other.logical_id},
            data_info{other.data_info.load(std::memory_order_relaxed)} { }

        void ResetDataInfo() {
            // runtime reset of data info values that are technically illegal
            // because dataless records are not allowed, and data_index is not aligned
            // also does not give a false positive on the ENTRY_UNUSED check.

            static constexpr uint32_t SIZE_NO_DATA = 0;
            static constexpr uint32_t INDEX_NO_DATA = 1;

            static constexpr DataInfo INFO_NO_DATA(INDEX_NO_DATA, SIZE_NO_DATA);

            // release: pairs with the acquire loads in EntriesRing::GetEntry
            data_info.store(INFO_NO_DATA, std::memory_order_release);
        }

        void SetUnused() {
            // runtime reset of data info to mark the entry as unused
            // release: pairs with the acquire loads in EntriesRing::GetEntry
            data_info.store(INFO_UNUSED, std::memory_order_release);
        }

        bool IsUnused() const {
            // An entry is unused only once it is committed (VALID) with no data: either
            // a startup slot, or a failed record after CreateRecord's SetUnused + Commit.
            // A RESERVED entry with INFO_UNUSED is a failed record whose owner has not
            // committed yet: it must not be reported as unused, otherwise a writer one
            // lap later could take the slot and its stamp CAS would then fail.
            //
            // Meant to be called on a snapshot (see EntriesRing::GetEntry): on a live
            // entry, the two loads below are not read together.
            const uint64_t value = logical_id.value.load(std::memory_order_relaxed);

            return LogicalID::ExtractStatus(value) == ENTRY_VALID
                && data_info.load(std::memory_order_relaxed) == INFO_UNUSED;
        }

        // Status of the record `id` in this (snapshot of a) slot:
        //  - ENTRY_INCONSISTENT: the slot holds another id: an older one (the writer
        //    that won `id` has not stamped it yet) or a newer one (`id` was recycled).
        //  - ENTRY_RESERVED:     `id` is being written.
        //  - ENTRY_UNUSED:       `id` is committed without data (startup, or a failed
        //    record).
        //  - ENTRY_VALID:        `id` is committed with data (invariant E6: data_info
        //    then points at the block `id` owns).
        // The id is compared first: a slot only ever means something for the id it
        // holds. (Reporting UNUSED for any id let a writer one lap ahead take a slot
        // whose current writer had not stamped yet, which could stall the log forever.)
        uint64_t GetStatusFromID(uint64_t id, uint64_t& old_id, std::memory_order mo) const {
            const uint64_t value = logical_id.value.load(mo);

            old_id = logical_id.ExtractSlot(value);

            if (old_id != id) {
                return ENTRY_INCONSISTENT;
            }
            else if (IsUnused()) {
                return ENTRY_UNUSED;
            }

            return logical_id.ExtractStatus(value);
        }

        uint64_t GetStatusFromID(uint64_t id, std::memory_order mo) const {
            uint64_t _;
            return GetStatusFromID(id, _, mo);
        }

        // Pre:  the caller owns `slot` and it is {slot, RESERVED} (W2).
        // Post: {slot, VALID}. The CAS is seq_cst, so it releases every earlier store of
        //   the caller (payload, owner headers, data_info) to readers that see VALID [M2].
        //   Cannot fail (S2).
        Success Commit(uint64_t slot) {
            uint64_t expected = LogicalID::Build(slot, ENTRY_RESERVED);
            const uint64_t target = LogicalID::Build(slot, ENTRY_VALID);

            if (!logical_id.value.compare_exchange_strong(expected, target)) {
                return Failure();
            }

            return Success();
        }
    };

    struct DataEntry {
        std::atomic<uint64_t> owner;
        char data[];
    };

    namespace EntriesRing {              
        static constexpr uint32_t ENTRIES_COUNT         = 0x1000;
        static constexpr uint64_t PHYSICAL_ID_MASK = ENTRIES_COUNT - 1;

        static constinit Entry* ring = nullptr;

        static constinit std::atomic<uint64_t> head = 0;
        static constinit std::atomic<uint64_t> tail = 0;

        static constexpr void Setup() {
            // Ensures the buffer is not using memory if the log is disabled
            // as the compiler may still allocate memory for it even if the
            // if-constexpr-condition evaluates to false.
            constexpr uint32_t BUFFER_SIZE = ENABLE_LOG ? ENTRIES_COUNT : 0;

            if constexpr (ENABLE_LOG) {
                static constinit Entry STATIC_ENTRIES_RING[BUFFER_SIZE] = { };

                static_assert(head.is_always_lock_free);
                static_assert(tail.is_always_lock_free);

                static_assert(
                    ENTRIES_COUNT > 128 && kern::isPowerOfTwo(ENTRIES_COUNT),
                    "ENTRIES_COUNT must be a power of two and greater than 128"
                );

                ring = STATIC_ENTRIES_RING;

                // Post: slot k holds {k - N, VALID, INFO_UNUSED} (63-bit arithmetic), i.e.
                // a committed record without data from the lap before id 0. So the first
                // writer of slot k (head == k) finds exactly the id it expects (k - N),
                // invariants E2/E3 hold from the start, and no logical_id value ever
                // repeats in a slot (needed by the GetEntry seqlock, assumption A4).
                // Must run before any writer.
                for (uint64_t k = 0; k < ENTRIES_COUNT; ++k) {
                    ring[k].logical_id.value.store(
                        LogicalID::Build((k - ENTRIES_COUNT) & LogicalID::SLOT_MASK, Entry::ENTRY_VALID),
                        std::memory_order_relaxed
                    );
                }
            }
        }

        static Entry* GetEntryPtr(uint64_t slot) {
            return &ring[slot & PHYSICAL_ID_MASK];
        }

        // Snapshot of slot `slot % N`.
        // Post: the returned (logical_id, data_info) pair was the slot's content at one
        //   instant (the data_info load). If it says {X, VALID}, data_info is the one X
        //   committed (E6). If it says RESERVED, data_info is some intermediate value of
        //   that writer and must be ignored (every caller does).
        // Loop: retries only while the slot's logical_id changes under it (at most a
        //   few times per lap: stamp and commit).
        static Entry GetEntry(uint64_t slot) {
            Entry* e = GetEntryPtr(slot);

            while (true) {
                const uint64_t id_before = e->logical_id.value.load(std::memory_order_acquire);

                // Seqlock read side. The data loads are acquire so that:
                // - the id re-check below cannot be reordered before them,
                // - if they observe a (release) store from a newer incarnation of the entry,
                //   the id change that preceded that store is visible to the re-check.
                // This replaces a read fence: TSan does not support atomic_thread_fence,
                // and acquire loads are plain moves on x86, so this costs nothing there.
                const DataInfo data_info = e->data_info.load(std::memory_order_acquire);

                const uint64_t id_after = e->logical_id.value.load(std::memory_order_relaxed);

                if (id_before == id_after) {
                    Entry result;
                    
                    result.logical_id.value.store(id_before, std::memory_order_relaxed);
                    result.data_info.store(data_info, std::memory_order_relaxed);

                    return result;
                }
            }
        }
    };

    namespace DataRing {
        // Logical position in the data ring. Positions grow monotonically and wrap
        // around at 2^32, which is fine as long as every comparison between two
        // positions is done through their unsigned difference (see DataLimitReached),
        // never with a plain < or >. Because MAX_DATA is a power of two dividing 2^32,
        // ring laps stay aligned across the 2^32 wrap. Must match DataInfo::index.
        using data_pos_t = uint32_t;

        static_assert(std::is_same_v<data_pos_t, decltype(DataInfo::index)>);

        static constexpr uint32_t AVG_ENTRY_DATA_SIZE = 64 * sizeof(char);
        static constexpr uint32_t MAX_ENTRY_DATA_SIZE = 8 * AVG_ENTRY_DATA_SIZE;
        static constexpr uint32_t MAX_DATA = EntriesRing::ENTRIES_COUNT * AVG_ENTRY_DATA_SIZE;
        static constexpr data_pos_t RING_MASK = MAX_DATA - 1;
        static constexpr data_pos_t WRAP_MASK = ~RING_MASK;

        static constexpr uint32_t ReadjustDataBlockSize(uint32_t size) {
            // add the size of the metadata
            size += sizeof(DataEntry);
            
            // extra memory that prevents alignment with DataEntry objects.
            const uint32_t extra = size % alignof(DataEntry);

            if (extra != 0) {
                // padding to add to reach alignment with DataEntry objects
                const uint32_t padding = alignof(DataEntry) - extra;
                size += padding;
            }

            return size;
        }

        // Longest message AddLogEntry accepts: the largest block below MAX_ENTRY_DATA_SIZE
        // (a multiple of the block alignment), minus the owner header and the NUL.
        static constexpr uint32_t MAX_MESSAGE_SIZE =
            (MAX_ENTRY_DATA_SIZE - 1) / alignof(DataEntry) * alignof(DataEntry)
            - sizeof(DataEntry) - 1;

        static constexpr bool IsValidSize(uint64_t size) {
            static_assert(MAX_ENTRY_DATA_SIZE < MAX_DATA);
            return size < MAX_ENTRY_DATA_SIZE;
        }

        // The size check of AddLogEntry, for a message of `size` bytes (NUL added).
        static constexpr bool IsValidMessageSize(uint32_t size) {
            return IsValidSize(ReadjustDataBlockSize(size + 1));
        }

        static constinit uint8_t* ring = nullptr;

        static constinit std::atomic<data_pos_t> head = 0;
        static constinit std::atomic<data_pos_t> tail = 0;

        static constexpr void Setup() {
            // Same as for EntriesRing.
            // Ensures the buffer is not using memory if the log is disabled
            // as the compiler may still allocate memory for it even if the
            // if-constexpr-condition evaluates to false.
            constexpr uint32_t BUFFER_SIZE = ENABLE_LOG ? MAX_DATA : 0;

            if constexpr (ENABLE_LOG) {
                static constinit uint8_t STATIC_DATA_RING[BUFFER_SIZE] = { 0 };

                static_assert(head.is_always_lock_free);
                static_assert(tail.is_always_lock_free);

                static_assert(
                    MAX_DATA > 8192 && kern::isPowerOfTwo(MAX_DATA),
                    "MAX_DATA must be a power of two and greater than 8192"
                );

                static_assert(MAX_MESSAGE_SIZE == Log::MAX_MESSAGE_SIZE);
                static_assert(IsValidMessageSize(MAX_MESSAGE_SIZE));
                static_assert(!IsValidMessageSize(MAX_MESSAGE_SIZE + 1));

                // keep stack small in case of ellipsis
                static_assert(MAX_MESSAGE_SIZE <= 1024);

                ring = STATIC_DATA_RING;
            }
        }

        static DataEntry* GetEntryPtr(data_pos_t data_index) {
            return reinterpret_cast<DataEntry*>(ring + (data_index & RING_MASK));
        }

        static constexpr data_pos_t GetWrap(data_pos_t position) {
            return position & WRAP_MASK;
        }

        static constexpr bool AreInSameWrap(const DataInfo& data_info) {
            return GetWrap(data_info.index) == GetWrap(data_info.end() - 1);
        }

        static constexpr bool IsValidRegion(data_pos_t begin, data_pos_t end) {
            return static_cast<data_pos_t>(end - begin) < MAX_DATA;
        }
    }

    using DataRing::data_pos_t;

    static constexpr uint64_t ConvertToLogicalSlot(uint64_t x) {
        return x & LogicalID::SLOT_MASK;
    }

    static constexpr uint64_t GetNextLogicalSlot(uint64_t current_slot) {
        return ConvertToLogicalSlot(current_slot + 1);
    }

    static constexpr uint64_t GetPreviousWrap(uint64_t current_slot) {
        return ConvertToLogicalSlot(current_slot - EntriesRing::ENTRIES_COUNT);
    }

    // Returns true iff NOT (current < limit <= current + M), comparing the true positions.
    // Pre (A2): -(2^32 - M) < limit - current < 2^32 (Arith.dataLimitReached_eq).
    // Every caller also has limit <= current + M (RelC), so in practice the result is
    // "current >= limit".
    static constexpr bool DataLimitReached(data_pos_t current, data_pos_t limit) {
        // Positions wrap at 2^32, so they are compared through their unsigned
        // distance, which is wrap-safe. If limit is ahead of current by:
        // - (0, MAX_DATA]
        //      -> still at most one wrap away, so more data needs to be reclaimed
        // - more than MAX_DATA (which includes limit being behind current, as the
        //   distance then wraps to a huge value)
        //      -> data has already been reclaimed, possibly by another thread
        // - 0 -> limit reached exactly.
        //
        // Note: like any wrapping counter, this is subject to ABA if a thread is
        // stalled for 4 GiB worth of log traffic between two accesses.
        const data_pos_t distance = limit - current;
        return !(distance != 0 && distance <= DataRing::MAX_DATA);
    }

    // Walks the blocks from `begin` until `limit` is reached.
    // Pre:  `begin` is a value DataRing::tail had (so a block boundary <= T, D2), and
    //       limit <= begin + M.
    // Loop invariant [WalkB]: `begin` is a block boundary <= H, and if the tail is still
    //   at its initial value, every block from there up to `begin` is committed (its
    //   owner is VALID and points at it).
    // Post (success): new_tail is a block boundary with limit <= new_tail, and if the
    //   tail has not moved, every block in between is committed, so the caller's tail
    //   CAS may pass them. (If the tail moved, the CAS fails and nothing is claimed.)
    // Post (failure): a block's owner is not committed yet, or its header is not
    //   written yet (stale bytes), or the walk started from a stale tail.
    static Success TryReleaseData(data_pos_t begin, data_pos_t limit, data_pos_t& new_tail) {
        while (!DataLimitReached(begin, limit)) {
            DataEntry* entry = DataRing::GetEntryPtr(begin);

            const uint64_t expected_entry_owner_id = entry->owner.load(std::memory_order_relaxed);
            const Entry current_owner = EntriesRing::GetEntry(expected_entry_owner_id);

            const DataInfo current_data_info = current_owner.data_info.load(std::memory_order_relaxed);
            const data_pos_t current_data_limit = current_data_info.end();

            const uint64_t status = current_owner.GetStatusFromID(expected_entry_owner_id, std::memory_order_relaxed);

            // Only a committed owner that points back at this block allows moving past
            // it: data_info.index == begin identifies the block, because each block
            // start is handed out once (D2) and only its owner stores it (E6). Anything
            // else means the header is stale (the block was just allocated and its
            // header is not written yet), or the owner is still writing: fail and let
            // the caller retry. ENTRY_UNUSED must not be skipped either: its data_info
            // is 0/0, so skipping it would move the tail back to position 0.
            if (status != Entry::ENTRY_VALID || current_data_info.index != begin) {
                return Failure();
            }

            begin = current_data_limit;
        }

        new_tail = begin;

        return Success();
    }

    // Moves DataRing::tail to at least `limit`.
    // Pre:  limit <= H (the end of an allocated block, or a new region's end - M).
    // Loop invariant [RelC]: current_tail is a value the tail had, and
    //   limit <= current_tail + M.
    // Post (success): T >= limit, permanently (T never decreases, D1).
    // Post (failure): the tail did not move and its first block's owner has not
    //   committed (a writer is in progress, or was lapped): transient.
    static Success ReleaseData(data_pos_t limit) {
        // acquire [M3]: if the tail is already past `limit`, the caller may overwrite the
        // released bytes; this load orders those writes after the previous owners'.
        data_pos_t current_tail = DataRing::tail.load(std::memory_order_acquire);
        data_pos_t next_tail = current_tail;

        while (!DataLimitReached(current_tail, limit)) {
            if (!TryReleaseData(current_tail, limit, next_tail).IsSuccess()) {
                const data_pos_t actual_tail = DataRing::tail.load(std::memory_order_acquire);

                if (actual_tail == current_tail) {
                    return Failure();
                }

                current_tail = actual_tail;
            }
            else if (DataRing::tail.compare_exchange_strong(current_tail, next_tail)) {
                return Success();
            }
        }

        return Success();
    }

    // Checks that the descriptor for id X = slot + N can be reused.
    // Pre:  `slot` is X - N where X was loaded from EntriesRing::head.
    // Post (success): slot X % N held {X - N, VALID}, that record's data (if any) is
    //   released (T >= its end), old_id == X - N, and EntriesRing::tail >= X - N + 1.
    //   If the head is still X, the slot keeps this content until the writer that wins
    //   X stamps it (W1): nobody else can change a committed slot.
    // Post (failure): the slot is RESERVED (a writer from a lap ago is still writing),
    //   holds another id (the winner of X - N has not stamped yet, or the slot was
    //   reused), or the release failed. All transient.
    static Success TryReserveSlot(uint64_t slot, uint64_t& old_id) {
        const Entry entry = EntriesRing::GetEntry(slot);

        const auto status = entry.GetStatusFromID(slot, old_id, std::memory_order_relaxed);

        if (status != Entry::ENTRY_UNUSED) {
            if (status != Entry::ENTRY_VALID) {
                // either block is reserved or is in the process of being reserved
                // fail and let caller and try again, in case the head has been updated
                return Failure();
            }

            const data_pos_t previous_region_end = entry.data_info.load(std::memory_order_relaxed).end();

            if (!ReleaseData(previous_region_end).IsSuccess()) {
                return Failure();
            }
        }

        EntriesRing::tail.compare_exchange_strong(slot, GetNextLogicalSlot(slot));

        return Success();
    }

    // Wins a descriptor id.
    // Loop invariant: current_head is a value EntriesRing::head had (so <= head), and
    //   after a successful TryReserveSlot, slot current_head % N = {current_head - N,
    //   VALID} for as long as the head is still current_head.
    // Post (success): the caller owns id X (E5): slot X % N = {X, RESERVED,
    //   INFO_NO_DATA}, and head <= X + N until it commits (W1, W2).
    //   The stamp CAS below cannot fail (S1).
    // Post (failure): the head did not move while TryReserveSlot kept failing:
    //   transient (the descriptor ring is full of records still being written).
    static Optional<uint64_t> AcquireNewEntry() {
        uint64_t current_head = EntriesRing::head.load(std::memory_order_relaxed);
        uint64_t next_head = current_head;
        uint64_t expected_id = current_head;

        bool redo = true;

        while (redo) {
            redo = false;

            do {
                expected_id = GetPreviousWrap(current_head);
                next_head = GetNextLogicalSlot(current_head);
                
                if (!TryReserveSlot(expected_id, expected_id).IsSuccess()) {
                    const uint64_t actual_head = EntriesRing::head.load(std::memory_order_relaxed);

                    if (actual_head == current_head) {
                        // descriptor is in a truly unavailable state, not just being reserved by another writer.
                        return {};
                    }

                    // update head an retry CAS loop
                    current_head = actual_head;
                    redo = true;

                    break;
                }
            } while (!EntriesRing::head.compare_exchange_strong(current_head, next_head, std::memory_order_seq_cst));
        }

        Entry* entry = EntriesRing::GetEntryPtr(current_head);

        uint64_t expected_logical_id = LogicalID::Build(expected_id, Entry::ENTRY_VALID);
        const uint64_t new_logical_id = LogicalID::Build(current_head, Entry::ENTRY_RESERVED);

        // Unreachable (S1): the slot still holds {current_head - N, VALID}, because only
        // the winner of current_head may stamp it and a committed slot never changes.
        if (!entry->logical_id.value.compare_exchange_strong(expected_logical_id, new_logical_id, std::memory_order_seq_cst)) {
            return {};
        }

        entry->ResetDataInfo();

        return current_head;
    }

    // Pre:  0 < data_info.size <= M.
    // Post: begin < end <= begin + 2 * size, and the data part (size bytes starting at
    //   begin, or at the next lap if the block wraps) lies inside [begin, end) and inside
    //   one lap (Arith.regionEnd_bounds, Arith.payload_in_block).
    static constexpr data_pos_t GetEndOfDataRegion(const DataInfo& data_info) {
        const data_pos_t actual_end = data_info.end();

        if (DataRing::AreInSameWrap(data_info)) {
            return actual_end;
        }

        // if the data wraps, split in two:
        // - a padding block to fill the current wrap
        // - a second block starting at the next ring wrap, containing the actual data
        // this allows producers and consumers to access the data through direct pointers,
        // which allows read and writes using a single memory copy, instead of two.

        // start of the next wrap + the previously readjusted data region's size
        return DataRing::GetWrap(actual_end) + data_info.size;
    }

    // Allocates the data block of the caller's record.
    // Pre:  the caller owns `entry` = {X, RESERVED} (W2), and X owns no block yet (D3).
    // Loop invariant: current_head is a value DataRing::head had (so <= H).
    // Post (success): the caller owns [begin, end): it is unreleased (begin >= T) and
    //   shares no physical byte with any other unreleased block (S4); the owner
    //   header(s) name X and data_info = (begin, end - begin).
    // Post (failure): nothing was allocated; data_info = INFO_NO_DATA.
    static Success AcquireDataSpace(Entry* entry, uint32_t size) {
        // reset to default values in case of failure
        entry->ResetDataInfo();

        if (size > DataRing::MAX_DATA) {
            return Failure();
        }
        else if (size == 0) {
            return Success();
        }

        size = DataRing::ReadjustDataBlockSize(size);

        if (!DataRing::IsValidSize(size)) {
            return Failure();
        }

        data_pos_t current_head = DataRing::head.load(std::memory_order_relaxed);
        data_pos_t region_begin = current_head;
        data_pos_t region_end   = current_head;

        do {
            region_begin = current_head;
            region_end = GetEndOfDataRegion(DataInfo(current_head, size));

            if (!DataRing::IsValidRegion(current_head, region_end)) {
                return Failure();
            }
            
            // Ensures old data up to a previous wrap has been cleared
            // so that no reserved data is being reclaimed.

            if (!ReleaseData(region_end - DataRing::MAX_DATA).IsSuccess()) {
                return Failure();
            }
        } while (!DataRing::head.compare_exchange_strong(current_head, region_end));

        const DataInfo region_info(region_begin, static_cast<data_pos_t>(region_end - region_begin));

        const uint64_t logical_id = entry->logical_id.value.load(std::memory_order_relaxed);

        DataEntry* const data = DataRing::GetEntryPtr(region_begin);

        const uint64_t owning_slot = entry->logical_id.ExtractSlot(logical_id);

        // release [M5]: a reader's copy may cover these bytes (blocks of different laps
        // do not line up); its tail check after the copy must then see the tail past its
        // own block.
        data->owner.store(owning_slot, std::memory_order_release);

        if (!DataRing::AreInSameWrap(region_info)) {
            // The second region always starts at the beginning of the next wrap
            // This is equivalent to data entry 0 as GetWrap(region_end) & DataRing::RING_MASK is 0;

            DataEntry* extra_data = DataRing::GetEntryPtr(0);

            extra_data->owner.store(owning_slot, std::memory_order_release);
        }

        // release: pairs with the acquire loads in EntriesRing::GetEntry

        entry->data_info.store(region_info, std::memory_order_release);

        return Success();
    }

    // Pre:  size > 0 (a VALID record never carries INFO_NO_DATA, E6).
    // Post (success): the caller owns a RESERVED record with a data block.
    // Post (failure): either no id was won, or the id was committed as unused (VALID,
    //   INFO_UNUSED) and owns no data.
    static Optional<uint64_t> CreateRecord(uint32_t size) {
        const Optional<uint64_t> slot_wrapper = AcquireNewEntry();

        if (!slot_wrapper.HasValue()) {
            return {};
        }

        const uint64_t slot = slot_wrapper.GetValue();

        Entry* entry = EntriesRing::GetEntryPtr(slot);

        if (!AcquireDataSpace(entry, size).IsSuccess()) {
            // mark unused before committing (the commit CAS releases these stores),
            // so the entry is never observable as VALID with the "no data" placeholder.
            entry->SetUnused();
            entry->Commit(slot);
            return {};
        }

        return {slot};
    }

    static char* GetDataPtrUnchecked(const Entry* entry) {
        const DataInfo region_info = entry->data_info.load(std::memory_order_relaxed);

        if (DataRing::AreInSameWrap(region_info)) {
            return &DataRing::GetEntryPtr(region_info.index)->data[0];
        }
        
        return &DataRing::GetEntryPtr(0)->data[0];
    }

    // Logical position of the header in front of the payload: the block start, or the
    // start of the next lap if the block wraps (same choice as GetDataPtrUnchecked,
    // Arith.dataStart).
    static constexpr data_pos_t GetPayloadHeader(const DataInfo& info) {
        return DataRing::AreInSameWrap(info) ? info.index : DataRing::GetWrap(info.end() - 1);
    }

    // Payload bytes of a block: block size minus the header. A multiple of 8 that holds
    // at least the message and its NUL terminator, inside the block and inside one lap
    // (Arith.payload_in_block).
    static constexpr uint32_t GetPayloadCapacity(const DataInfo& info) {
        return static_cast<uint32_t>(info.end() - GetPayloadHeader(info)) - sizeof(DataEntry);
    }

    // [M5] Payloads are written and read 8 bytes at a time, with release stores and
    // acquire loads (plain moves on x86). If a reader's copy sees a word written by a
    // later writer of the same physical bytes, that writer had already seen the tail
    // past the reader's block ([M3]), so the reader's tail check after the copy sees it
    // too and the copy is discarded. Atomic accesses also make these concurrent
    // accesses race-free for the C++ memory model and TSan.

    // Pre:  `dst` is the 8-aligned payload of a block the caller owns, with at least
    //       size + 1 bytes of capacity.
    // Post: dst holds `size` bytes of `message`, a NUL, then zeros up to the next 8-byte
    //       boundary.
    static void WritePayload(char* dst, const char* message, uint32_t size) {
        uint32_t i = 0;

        for (; i + sizeof(uint64_t) <= size; i += sizeof(uint64_t)) {
            uint64_t word;
            Utils::memcpy(&word, message + i, sizeof(word));
            std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(dst + i))
                .store(word, std::memory_order_release);
        }

        // last bytes, NUL terminator and padding
        uint64_t word = 0;
        Utils::memcpy(&word, message + i, size - i);
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(dst + i))
            .store(word, std::memory_order_release);
    }

    // Pre:  `src` is the 8-aligned payload of a block, `capacity` a multiple of 8.
    // Post: dst holds a copy of the `capacity` bytes. It is only meaningful if the block
    //       is still unreleased afterwards (IsUnreleased).
    static void ReadPayload(char* dst, const char* src, uint32_t capacity) {
        for (uint32_t i = 0; i < capacity; i += sizeof(uint64_t)) {
            const uint64_t word =
                std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(const_cast<char*>(src + i)))
                    .load(std::memory_order_acquire);
            Utils::memcpy(dst + i, &word, sizeof(word));
        }
    }

    // True while the block starting at `index` is unreleased (T <= index): since it was
    // allocated, nobody but its owner wrote its bytes (S4).
    // Pre (A2): T and index are less than 2^32 - M apart.
    // The load may be relaxed: it comes after the acquire loads of ReadPayload, which
    // keep it from being performed before them [M5].
    static bool IsUnreleased(data_pos_t index) {
        const data_pos_t tail = DataRing::tail.load(std::memory_order_relaxed);
        return static_cast<data_pos_t>(index - tail) < DataRing::MAX_DATA;
    }

    // Slot `id % N` holds `seen` instead of `id`. By E3, `seen` is either `id - N` (the
    // writer that won `id` has not stamped it yet) or newer than `id` (`id` was recycled).
    static constexpr bool IsOlderId(uint64_t seen, uint64_t id) {
        return ConvertToLogicalSlot(id - seen) <= EntriesRing::ENTRIES_COUNT;
    }

    // Pre:  `message` points to `size` bytes; no NUL terminator needed, but no NUL byte
    //       inside either (ReadEntries ends the message at the first NUL).
    // Post (success): the message, NUL-terminated, is the payload of a committed record.
    // Post (failure): nothing visible changed, except possibly an id committed as unused.
    static Success AddLogEntry(const char* message, uint32_t size) {
        if (size == 0) {
            return Success();
        }
        
        // first check guards against overflow in the computations below
        if (message == nullptr || !DataRing::IsValidSize(size)) {
            return Failure();
        }

        // validate the full block size (header + alignment padding) up front, the same
        // way AcquireDataSpace does, so an oversized message fails before it consumes
        // a descriptor.
        if (!DataRing::IsValidMessageSize(size)) {
            return Failure();
        }

        const uint32_t actual_size = size + 1; // null terminator

        const Optional<uint64_t> slot_wrapper = CreateRecord(actual_size);

        if (!slot_wrapper.HasValue()) {
            return Failure();
        }

        const uint64_t slot = slot_wrapper.GetValue();

        Entry* const entry = EntriesRing::GetEntryPtr(slot);

        char* const data = GetDataPtrUnchecked(entry);

        WritePayload(data, message, size);

        // Cannot fail within this context, so status can be discarded.
        entry->Commit(slot);

        return Success();
    }

    // One record in the buffer filled by ReadEntries. Records are packed back to back,
    // each starting on an 8-byte boundary.
    struct Record {
        uint64_t id;        // descriptor id. A jump between two records means the ids in
                            // between failed (no data) or were lost before being read.
        uint32_t size;      // message length, without the NUL terminator
        uint32_t reserved;
        char data[];        // the message, NUL-terminated

        // Bytes a record with a `size`-byte message takes in the buffer.
        static constexpr size_t Span(uint32_t size) {
            return (sizeof(Record) + size + 1 + alignof(Record) - 1) & ~(alignof(Record) - 1);
        }
    };

    static_assert(sizeof(Record) == 16 && alignof(Record) == 8);

    // A buffer of this size always has room for the next record.
    static constexpr size_t MIN_READ_BUFFER = sizeof(Record) + DataRing::MAX_ENTRY_DATA_SIZE;

    enum class Error {
        RESYNC,             // `from` was recycled before being read: restart at SyncRead()
        BUFFER_TOO_SMALL    // the next record does not fit in an empty buffer
    };

    // Oldest id that may still be readable (E1): where a reader starts, and where it
    // restarts after Error::RESYNC.
    static uint64_t SyncRead() {
        return EntriesRing::tail.load(std::memory_order_relaxed);
    }

    // Copies committed records, in id order and starting at id `from`, into `buffer`.
    // Pre:  `from` comes from SyncRead() or a previous call (so from <= head), and
    //       `buffer` is 8-byte aligned.
    // Post (value n): buffer[0, n) holds the records read and `from` is the next id to
    //   read. Each record is exactly what its writer wrote: it is returned only if its
    //   block was still unreleased after the copy, and then nobody wrote those bytes
    //   since the record was committed (R2 reader_copy_clean, R3 reader_owner_done).
    //   Reading stops at the head, at an id still being written (RESERVED, or won but
    //   not stamped yet), or when the buffer is full. Ids are skipped when committed
    //   without data (failed records) or when their data was released before the copy
    //   finished (lost: the writers lapped this record).
    // Post (RESYNC): nothing was read and `from` was recycled: the writers lapped the
    //   reader. `from` is unchanged; restart at SyncRead().
    // Post (BUFFER_TOO_SMALL): nothing was read; the next record needs more than `size`
    //   bytes (MIN_READ_BUFFER always suffices).
    // Readers write no shared state, so any number of them can run concurrently.
    static Response<Error, size_t> ReadEntries(uint64_t& from, uint8_t* buffer, size_t size) {
        size_t used = 0;

        while (from != EntriesRing::head.load(std::memory_order_relaxed)) {
            const Entry entry = EntriesRing::GetEntry(from);

            uint64_t seen_id = 0;
            const uint64_t status = entry.GetStatusFromID(from, seen_id, std::memory_order_relaxed);

            if (status == Entry::ENTRY_RESERVED) {
                // still being written: stop, so records come out in id order
                break;
            }
            else if (status == Entry::ENTRY_INCONSISTENT) {
                if (IsOlderId(seen_id, from)) {
                    // won but not stamped yet: wait for it
                    break;
                }

                // recycled before being read
                if (used == 0) {
                    return Response<Error, size_t>(Error::RESYNC);
                }

                break;
            }
            else if (status == Entry::ENTRY_UNUSED) {
                // committed without data (failed record): nothing to read
                from = GetNextLogicalSlot(from);
                continue;
            }

            // ENTRY_VALID: copy the whole payload area, then check that the block was
            // still unreleased once the copy was done.
            const DataInfo info = entry.data_info.load(std::memory_order_relaxed);
            const uint32_t capacity = GetPayloadCapacity(info);

            if (size - used < sizeof(Record) + capacity) {
                if (used == 0) {
                    return Response<Error, size_t>(Error::BUFFER_TOO_SMALL);
                }

                break;
            }

            Record* const record = reinterpret_cast<Record*>(buffer + used);

            ReadPayload(record->data, GetDataPtrUnchecked(&entry), capacity);

            if (!IsUnreleased(info.index)) {
                // released before or during the copy: the bytes may belong to a newer
                // block. The record is lost; move on instead of resyncing, since the
                // tail of the descriptor ring may point at this very id.
                from = GetNextLogicalSlot(from);
                continue;
            }

            // the writer always stores a NUL (WritePayload); bounded anyway
            uint32_t length = 0;

            while (length + 1 < capacity && record->data[length] != '\0') {
                ++length;
            }

            record->id = from;
            record->size = length;
            record->reserved = 0;
            record->data[length] = '\0';

            used += Record::Span(length);
            from = GetNextLogicalSlot(from);
        }

        return Response<Error, size_t>(used);
    }

    // Prints every record still in the log, oldest first, one per line.
    // Pre: no writer can run any more (triggerPanic waited for pending_operations).
    static void DumpLog() {
        // static: the panic path may be short on stack, and only one CPU dumps
        alignas(Record) static uint8_t buffer[MIN_READ_BUFFER];

        uint64_t from = SyncRead();

        while (true) {
            const auto response = ReadEntries(from, buffer, sizeof(buffer));

            if (response.CheckError()) {
                if (response.GetError() != Error::RESYNC) {
                    // BUFFER_TOO_SMALL: cannot happen with MIN_READ_BUFFER
                    break;
                }

                // only possible if a writer was still running: jump to the oldest record
                const uint64_t oldest = SyncRead();

                if (oldest == from) {
                    break;
                }

                from = oldest;
                continue;
            }

            const size_t bytes = response.GetValue();

            if (bytes == 0) {
                // reached the head, or a record left RESERVED by a halted writer
                break;
            }

            for (size_t offset = 0; offset < bytes; ) {
                const Record* const record = reinterpret_cast<const Record*>(buffer + offset);

                TextScreen::blitText(record->data, record->size);

                offset += Record::Span(record->size);
            }
        }
    }

    static std::atomic<size_t> pending_operations = 0;
    static std::atomic<bool> panic_protection = false;

    class LogPanicGuard {
    private:
        bool valid = false;
        
    public:
        LogPanicGuard() {
            if (panic_protection.load(std::memory_order_relaxed)) {
                valid = false;
            }
            else {
                pending_operations.fetch_add(1, std::memory_order_seq_cst);

                valid = !panic_protection.load(std::memory_order_seq_cst);

                if (!valid) {
                    pending_operations.fetch_sub(1, std::memory_order_release);
                }
            }
        }

        ~LogPanicGuard() {
            if (valid) {
                pending_operations.fetch_sub(1, std::memory_order_release);
            }
        }

        bool IsValid() const {
            return valid;
        }
    };
}

namespace Log {
    void Setup() {
        if constexpr (ENABLE_LOG) {
            EntriesRing::Setup();
            DataRing::Setup();
        }
    }

    void putc(char c) {
        if constexpr (ENABLE_LOG) {
            LogPanicGuard guard{};
            
            if (guard.IsValid() && c != '\0') {
                const char* message = &c;
                AddLogEntry(message, 1);
            }
        }
    }

    void puts(const char* message) {
        if constexpr (ENABLE_LOG) {
            LogPanicGuard guard{};

            if (guard.IsValid() && message != nullptr) {
                size_t size = 0;

                while (size < MAX_MESSAGE_SIZE && message[size] != '\0') {
                    ++size;
                }

                if (size < MAX_MESSAGE_SIZE || message[MAX_MESSAGE_SIZE] == '\0') {
                    AddLogEntry(message, size);
                }
                else {
                    // too long: keep the start, truncate the end with "...\n\r"

                    char new_message[MAX_MESSAGE_SIZE];
                    Utils::memcpy(new_message, message, (MAX_MESSAGE_SIZE - 5) * sizeof(char));
                    new_message[MAX_MESSAGE_SIZE - 1] = '\r';
                    new_message[MAX_MESSAGE_SIZE - 2] = '\n';
                    new_message[MAX_MESSAGE_SIZE - 3] = '.';
                    new_message[MAX_MESSAGE_SIZE - 4] = '.';
                    new_message[MAX_MESSAGE_SIZE - 5] = '.';
                    AddLogEntry(new_message, MAX_MESSAGE_SIZE);
                }
            }
        }
    }

    void preparePanic() {
        panic_protection.store(true, std::memory_order_seq_cst);
    }

    void triggerPanic() {
        while (pending_operations.load(std::memory_order_acquire) != 0) {
            __asm__ volatile("pause");
        }

        DumpLog();
    }
}
