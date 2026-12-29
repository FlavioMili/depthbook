#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "depth_parser.hpp"
#include "types.hpp"

namespace depthbook
{

enum class SyncAction : std::uint8_t
{
  buffered,         // waiting for a snapshot; event kept
  request_snapshot, // caller must fetch a REST snapshot now
  applied,          // event applied; book is live
  ignored_stale,    // event entirely older than the book (u <= local id)
  gap_resync,       // sequence gap: book discarded, caller must fetch a snapshot
};

enum class SnapshotAction : std::uint8_t
{
  live,       // snapshot + buffered events applied; book is live
  refetch,    // snapshot older than the first buffered event: fetch again
  gap_resync, // buffered events do not connect: book discarded, fetch again
};

// Binance "How to manage a local order book correctly", as a pure state
// machine (no I/O, fully testable offline):
//   1. buffer stream events; the first one triggers a snapshot request;
//   2. snapshot.lastUpdateId < first buffered U  -> refetch;
//   3. drop buffered events with u <= lastUpdateId;
//   4. the first remaining event must satisfy U <= lastUpdateId + 1 <= u
//      (the docs say "lastUpdateId within [U;u]", which read literally
//      rejects the valid boundary U == lastUpdateId + 1);
//   5. live: u <= local -> ignore; U > local + 1 -> gap, discard and resync;
//      otherwise apply and set local = u.
template <class Book> class BookSync
{
public:
  explicit BookSync(Book& book, std::size_t max_buffered = 4096)
      : book_(book), max_buffered_(max_buffered)
  {
  }

  [[nodiscard]] SyncAction on_update(const DepthMessage& ev)
  {
    if (live_)
    {
      if (!ev.has_update_ids())
        return resync_with(ev);
      if (ev.last_id <= local_id_)
        return SyncAction::ignored_stale;
      if (ev.first_id > local_id_ + 1)
        return resync_with(ev);
      book_.apply(ev.bids, ev.asks);
      local_id_ = ev.last_id;
      return SyncAction::applied;
    }
    if (!ev.has_update_ids())
      return SyncAction::buffered; // unusable for sequencing; drop
    if (buffer_.size() >= max_buffered_)
      return resync_with(ev);
    buffer_.push_back(ev);
    if (!snapshot_requested_)
    {
      snapshot_requested_ = true;
      return SyncAction::request_snapshot;
    }
    return SyncAction::buffered;
  }

  [[nodiscard]] SnapshotAction on_snapshot(const DepthMessage& snap)
  {
    if (!buffer_.empty() && snap.last_id < buffer_.front().first_id)
      return SnapshotAction::refetch;
    book_.load_snapshot(snap.bids, snap.asks);
    local_id_ = snap.last_id;
    bool first = true;
    for (const DepthMessage& ev : buffer_)
    {
      if (ev.last_id <= local_id_)
        continue;
      const bool connects = first ? (ev.first_id <= local_id_ + 1 && local_id_ + 1 <= ev.last_id)
                                  : (ev.first_id <= local_id_ + 1);
      if (!connects)
      {
        reset();
        snapshot_requested_ = true;
        return SnapshotAction::gap_resync;
      }
      book_.apply(ev.bids, ev.asks);
      local_id_ = ev.last_id;
      first = false;
    }
    buffer_.clear();
    live_ = true;
    snapshot_requested_ = false;
    return SnapshotAction::live;
  }

  // Discard everything (e.g. after a disconnect).
  void reset()
  {
    book_.clear();
    buffer_.clear();
    live_ = false;
    snapshot_requested_ = false;
    local_id_ = 0;
  }

  [[nodiscard]] bool live() const noexcept { return live_; }
  [[nodiscard]] UpdateId local_id() const noexcept { return local_id_; }
  [[nodiscard]] std::size_t buffered() const noexcept { return buffer_.size(); }

private:
  SyncAction resync_with(const DepthMessage& ev)
  {
    reset();
    if (ev.has_update_ids())
      buffer_.push_back(ev);
    snapshot_requested_ = true;
    return SyncAction::gap_resync;
  }

  Book& book_;
  std::size_t max_buffered_ = 4096;
  std::vector<DepthMessage> buffer_;
  UpdateId local_id_ = 0;
  bool live_ = false;
  bool snapshot_requested_ = false;
};

} // namespace depthbook
