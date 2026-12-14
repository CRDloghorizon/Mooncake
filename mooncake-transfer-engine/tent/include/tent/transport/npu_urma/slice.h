// Copyright 2026 KVCache.AI
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_SLICE_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_SLICE_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tent/common/types.h"
#include "tent/runtime/topology.h"

namespace mooncake::tent::npu_urma {

inline uint64_t steadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Identifies one local-device to remote-device posting path. Endpoint
// generation is part of the identity so a completion from a retired endpoint
// cannot be mistaken for work posted on its replacement.
struct NpuUrmaPostPath {
    Topology::NicID local_topology_id{-1};
    SegmentID remote_segment_id{LOCAL_SEGMENT_ID};
    int remote_device_id{-1};
    uint64_t endpoint_generation{0};

    bool operator==(const NpuUrmaPostPath&) const = default;

    [[nodiscard]] bool valid() const {
        return local_topology_id >= 0 && remote_device_id >= 0 &&
               endpoint_generation != 0;
    }
};

struct NpuUrmaPostPathHash {
    size_t operator()(const NpuUrmaPostPath& path) const noexcept {
        size_t seed = std::hash<int>{}(path.local_topology_id);
        auto combine = [&seed](size_t value) {
            seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        combine(std::hash<SegmentID>{}(path.remote_segment_id));
        combine(std::hash<int>{}(path.remote_device_id));
        combine(std::hash<uint64_t>{}(path.endpoint_generation));
        return seed;
    }
};

enum class NpuUrmaSliceState : uint8_t {
    kInitial,
    kQueued,
    kPosting,
    kPosted,
    kRetryPending,
    kCompleted,
    kFailed,
    kTimedOut,
    kCanceled,
    kInvalid,
};

inline bool isTerminal(NpuUrmaSliceState state) {
    switch (state) {
        case NpuUrmaSliceState::kCompleted:
        case NpuUrmaSliceState::kFailed:
        case NpuUrmaSliceState::kTimedOut:
        case NpuUrmaSliceState::kCanceled:
        case NpuUrmaSliceState::kInvalid:
            return true;
        default:
            return false;
    }
}

inline TransferStatusEnum transferStatus(NpuUrmaSliceState state) {
    switch (state) {
        case NpuUrmaSliceState::kInitial:
            return INITIAL;
        case NpuUrmaSliceState::kCompleted:
            return COMPLETED;
        case NpuUrmaSliceState::kFailed:
            return FAILED;
        case NpuUrmaSliceState::kTimedOut:
            return TIMEOUT;
        case NpuUrmaSliceState::kCanceled:
            return CANCELED;
        case NpuUrmaSliceState::kInvalid:
            return INVALID;
        default:
            return PENDING;
    }
}

inline bool isTerminal(TransferStatusEnum status) {
    return status == COMPLETED || status == FAILED || status == TIMEOUT ||
           status == CANCELED || status == INVALID;
}

inline NpuUrmaSliceState sliceState(TransferStatusEnum status) {
    switch (status) {
        case COMPLETED:
            return NpuUrmaSliceState::kCompleted;
        case FAILED:
            return NpuUrmaSliceState::kFailed;
        case TIMEOUT:
            return NpuUrmaSliceState::kTimedOut;
        case CANCELED:
            return NpuUrmaSliceState::kCanceled;
        case INVALID:
            return NpuUrmaSliceState::kInvalid;
        case INITIAL:
            return NpuUrmaSliceState::kInitial;
        case PENDING:
        default:
            return NpuUrmaSliceState::kQueued;
    }
}

struct NpuUrmaSliceSpec {
    void* local_address{nullptr};
    uint64_t remote_address{0};
    size_t length{0};
    size_t request_offset{0};
    uint32_t max_retries{0};
};

struct NpuUrmaAttemptToken {
    uint64_t slice_id{0};
    uint32_t attempt{0};
    NpuUrmaPostPath path{};

    bool operator==(const NpuUrmaAttemptToken&) const = default;

    [[nodiscard]] bool valid() const {
        return slice_id != 0 && attempt != 0 && path.valid();
    }
};

enum class NpuUrmaAttemptResolution : uint8_t {
    kIgnored,
    kRetryScheduled,
    kTerminal,
};

struct NpuUrmaSliceSnapshot {
    uint64_t id{0};
    NpuUrmaSliceState state{NpuUrmaSliceState::kInitial};
    NpuUrmaPostPath path{};
    uint32_t attempt{0};
    uint32_t retry_count{0};
    uint32_t max_retries{0};
    bool cancel_requested{false};
    size_t transferred_bytes{0};
    uint64_t created_ns{0};
    uint64_t queued_ns{0};
    uint64_t attempt_started_ns{0};
    uint64_t posted_ns{0};
    uint64_t terminal_ns{0};
};

struct NpuUrmaTask;
class NpuUrmaSlice;

// Safe user-context payload for a posted operation. Holding this token keeps
// the slice alive until the device completion has been dispatched, while the
// slice itself keeps only a weak reference to its parent task.
struct NpuUrmaCompletionToken {
    std::shared_ptr<NpuUrmaSlice> slice;
    NpuUrmaAttemptToken attempt{};

    [[nodiscard]] bool valid() const;
    bool markPosted(uint64_t now_ns = 0) const;
    NpuUrmaAttemptResolution resolve(TransferStatusEnum outcome,
                                size_t transferred_bytes, bool retryable,
                                uint64_t now_ns = 0) const;
};

// A logical slice is owned by its NpuUrmaTask and by any in-flight completion
// token. It keeps only a weak reference back to the task, avoiding a cycle and
// allowing a late completion to be discarded safely after batch teardown.
class NpuUrmaSlice : public std::enable_shared_from_this<NpuUrmaSlice> {
   public:
    using Ptr = std::shared_ptr<NpuUrmaSlice>;

    NpuUrmaSlice(const NpuUrmaSlice&) = delete;
    NpuUrmaSlice& operator=(const NpuUrmaSlice&) = delete;

    [[nodiscard]] uint64_t id() const { return id_; }
    [[nodiscard]] const NpuUrmaSliceSpec& spec() const { return spec_; }

    bool markQueued(uint64_t now_ns = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancel_requested_.load(std::memory_order_acquire) ||
            isTerminal(state_)) {
            return false;
        }
        if (state_ != NpuUrmaSliceState::kInitial &&
            state_ != NpuUrmaSliceState::kRetryPending) {
            return false;
        }
        state_ = NpuUrmaSliceState::kQueued;
        queued_ns_ = normalizedNow(now_ns);
        return true;
    }

    // Claims this slice for one posting attempt. A cancellation racing after
    // this point is best-effort: the posting thread owns the device boundary
    // and must resolve the attempt instead of reporting an immediate cancel.
    std::optional<NpuUrmaAttemptToken> beginAttempt(const NpuUrmaPostPath& path,
                                               uint64_t now_ns = 0) {
        if (!path.valid()) return std::nullopt;
        bool canceled = false;
        TransferStatusEnum terminal_status = PENDING;
        size_t terminal_bytes = 0;
        std::optional<NpuUrmaAttemptToken> token;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (isTerminal(state_)) return std::nullopt;
            if (cancel_requested_.load(std::memory_order_acquire)) {
                if (state_ == NpuUrmaSliceState::kInitial ||
                    state_ == NpuUrmaSliceState::kQueued ||
                    state_ == NpuUrmaSliceState::kRetryPending) {
                    setTerminalLocked(CANCELED, 0, normalizedNow(now_ns));
                    canceled = true;
                    terminal_status = CANCELED;
                }
            } else if (state_ == NpuUrmaSliceState::kInitial ||
                       state_ == NpuUrmaSliceState::kQueued ||
                       state_ == NpuUrmaSliceState::kRetryPending) {
                state_ = NpuUrmaSliceState::kPosting;
                path_ = path;
                ++attempt_;
                attempt_started_ns_ = normalizedNow(now_ns);
                posted_ns_ = 0;
                token = NpuUrmaAttemptToken{id_, attempt_, path_};
            }
        }
        if (canceled) notifyTaskTerminal(terminal_status, terminal_bytes);
        return token;
    }

    [[nodiscard]] std::optional<NpuUrmaCompletionToken> completionToken(
        const NpuUrmaAttemptToken& token) {
        auto self = weak_from_this().lock();
        if (!self) return std::nullopt;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!matchesActiveAttemptLocked(token) ||
            (state_ != NpuUrmaSliceState::kPosting &&
             state_ != NpuUrmaSliceState::kPosted)) {
            return std::nullopt;
        }
        return NpuUrmaCompletionToken{std::move(self), token};
    }

    bool markPosted(const NpuUrmaAttemptToken& token, uint64_t now_ns = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!matchesActiveAttemptLocked(token) ||
            state_ != NpuUrmaSliceState::kPosting) {
            return false;
        }
        state_ = NpuUrmaSliceState::kPosted;
        posted_ns_ = normalizedNow(now_ns);
        return true;
    }

    // Linearization point immediately before crossing the native post
    // boundary. Cancellation that wins this mutex prevents the WR from being
    // posted and terminalizes the slice; cancellation after this point is
    // best-effort and waits for completion/drain.
    bool tryCommitPost(const NpuUrmaAttemptToken& token, uint64_t now_ns = 0) {
        bool canceled = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!matchesActiveAttemptLocked(token) ||
                state_ != NpuUrmaSliceState::kPosting) {
                return false;
            }
            if (cancel_requested_.load(std::memory_order_acquire)) {
                setTerminalLocked(CANCELED, 0, normalizedNow(now_ns));
                canceled = true;
            } else {
                state_ = NpuUrmaSliceState::kPosted;
                posted_ns_ = normalizedNow(now_ns);
            }
        }
        if (canceled) notifyTaskTerminal(CANCELED, 0);
        return !canceled;
    }

    // Resolves exactly one posting attempt. Retriable errors move the logical
    // slice back to kRetryPending without notifying the task. Duplicate or
    // stale completions are ignored by matching attempt and endpoint
    // generation. Only the final resolution contributes task bytes/status.
    NpuUrmaAttemptResolution resolveAttempt(const NpuUrmaAttemptToken& token,
                                       TransferStatusEnum outcome,
                                       size_t transferred_bytes, bool retryable,
                                       uint64_t now_ns = 0) {
        bool terminal = false;
        TransferStatusEnum terminal_status = PENDING;
        size_t terminal_bytes = 0;
        NpuUrmaAttemptResolution resolution = NpuUrmaAttemptResolution::kIgnored;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!matchesActiveAttemptLocked(token) ||
                (state_ != NpuUrmaSliceState::kPosting &&
                 state_ != NpuUrmaSliceState::kPosted) ||
                !isTerminal(outcome)) {
                return NpuUrmaAttemptResolution::kIgnored;
            }

            const bool canceled =
                cancel_requested_.load(std::memory_order_acquire);
            if (outcome != COMPLETED && retryable && !canceled &&
                retry_count_ < spec_.max_retries) {
                ++retry_count_;
                state_ = NpuUrmaSliceState::kRetryPending;
                queued_ns_ = normalizedNow(now_ns);
                resolution = NpuUrmaAttemptResolution::kRetryScheduled;
            } else {
                terminal_status =
                    (canceled && outcome != COMPLETED) ? CANCELED : outcome;
                setTerminalLocked(terminal_status, transferred_bytes,
                                  normalizedNow(now_ns));
                terminal_bytes = transferred_bytes_;
                terminal = true;
                resolution = NpuUrmaAttemptResolution::kTerminal;
            }
        }
        if (terminal) notifyTaskTerminal(terminal_status, terminal_bytes);
        return resolution;
    }

    // Resolves work that failed (or completed locally) before any adapter post.
    // It deliberately refuses to terminalize kPosting/kPosted work; those must
    // drain through resolveAttempt().
    NpuUrmaAttemptResolution resolveBeforePost(TransferStatusEnum outcome,
                                          size_t transferred_bytes,
                                          bool retryable, uint64_t now_ns = 0) {
        bool terminal = false;
        TransferStatusEnum terminal_status = outcome;
        size_t terminal_bytes = 0;
        NpuUrmaAttemptResolution resolution = NpuUrmaAttemptResolution::kIgnored;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!isTerminal(outcome) || isTerminal(state_) ||
                state_ == NpuUrmaSliceState::kPosting ||
                state_ == NpuUrmaSliceState::kPosted) {
                return NpuUrmaAttemptResolution::kIgnored;
            }
            const bool canceled =
                cancel_requested_.load(std::memory_order_acquire);
            if (outcome != COMPLETED && retryable && !canceled &&
                retry_count_ < spec_.max_retries) {
                ++retry_count_;
                state_ = NpuUrmaSliceState::kRetryPending;
                queued_ns_ = normalizedNow(now_ns);
                resolution = NpuUrmaAttemptResolution::kRetryScheduled;
            } else {
                if (canceled && outcome != COMPLETED) {
                    terminal_status = CANCELED;
                }
                setTerminalLocked(terminal_status, transferred_bytes,
                                  normalizedNow(now_ns));
                terminal_bytes = transferred_bytes_;
                terminal = true;
                resolution = NpuUrmaAttemptResolution::kTerminal;
            }
        }
        if (terminal) notifyTaskTerminal(terminal_status, terminal_bytes);
        return resolution;
    }

    bool tryResolveBeforePost(TransferStatusEnum outcome,
                              size_t transferred_bytes = 0,
                              uint64_t now_ns = 0) {
        return resolveBeforePost(outcome, transferred_bytes, false, now_ns) ==
               NpuUrmaAttemptResolution::kTerminal;
    }

    // Best-effort cancellation. Unclaimed work becomes terminal immediately;
    // posting or posted work only observes the flag and must still be resolved
    // by its device completion.
    bool requestCancellation(uint64_t now_ns = 0) {
        cancel_requested_.store(true, std::memory_order_release);
        bool terminal = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ == NpuUrmaSliceState::kInitial ||
                state_ == NpuUrmaSliceState::kQueued ||
                state_ == NpuUrmaSliceState::kRetryPending) {
                setTerminalLocked(CANCELED, 0, normalizedNow(now_ns));
                terminal = true;
            }
        }
        if (terminal) notifyTaskTerminal(CANCELED, 0);
        return terminal;
    }

    [[nodiscard]] bool cancellationRequested() const {
        return cancel_requested_.load(std::memory_order_acquire);
    }

    [[nodiscard]] NpuUrmaSliceSnapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return NpuUrmaSliceSnapshot{
            id_,
            state_,
            path_,
            attempt_,
            retry_count_,
            spec_.max_retries,
            cancel_requested_.load(std::memory_order_acquire),
            transferred_bytes_,
            created_ns_,
            queued_ns_,
            attempt_started_ns_,
            posted_ns_,
            terminal_ns_};
    }

   private:
    friend struct NpuUrmaTask;

    NpuUrmaSlice(uint64_t id, NpuUrmaSliceSpec spec, std::weak_ptr<NpuUrmaTask> task,
            uint64_t created_ns)
        : id_(id),
          spec_(std::move(spec)),
          task_(std::move(task)),
          created_ns_(normalizedNow(created_ns)) {}

    static uint64_t normalizedNow(uint64_t now_ns) {
        return now_ns == 0 ? steadyNowNs() : now_ns;
    }

    bool matchesActiveAttemptLocked(const NpuUrmaAttemptToken& token) const {
        return token.slice_id == id_ && token.attempt == attempt_ &&
               token.path == path_;
    }

    void setTerminalLocked(TransferStatusEnum status, size_t bytes,
                           uint64_t now_ns) {
        state_ = sliceState(status);
        transferred_bytes_ = std::min(bytes, spec_.length);
        terminal_ns_ = now_ns;
    }

    void notifyTaskTerminal(TransferStatusEnum status, size_t bytes);

    const uint64_t id_;
    const NpuUrmaSliceSpec spec_;
    std::weak_ptr<NpuUrmaTask> task_;

    mutable std::mutex mutex_;
    NpuUrmaSliceState state_{NpuUrmaSliceState::kInitial};
    NpuUrmaPostPath path_{};
    uint32_t attempt_{0};
    uint32_t retry_count_{0};
    std::atomic<bool> cancel_requested_{false};
    size_t transferred_bytes_{0};
    uint64_t created_ns_{0};
    uint64_t queued_ns_{0};
    uint64_t attempt_started_ns_{0};
    uint64_t posted_ns_{0};
    uint64_t terminal_ns_{0};
};

struct NpuUrmaTaskSnapshot {
    TransferStatus status{PENDING, 0};
    size_t total_bytes{0};
    size_t total_slices{0};
    size_t resolved_slices{0};
    size_t remaining_slices{0};
    size_t successful_slices{0};
    bool sealed{false};
    bool cancel_requested{false};
    uint64_t created_ns{0};
    uint64_t deadline_ns{0};
    uint64_t terminal_ns{0};
};

struct NpuUrmaTask : public std::enable_shared_from_this<NpuUrmaTask> {
   public:
    using Ptr = std::shared_ptr<NpuUrmaTask>;
    using TerminalCallback = std::function<void(const TransferStatus&)>;

    static Ptr create(Request request, TerminalCallback terminal_callback = {},
                      uint64_t created_ns = 0) {
        return Ptr(new NpuUrmaTask(std::move(request), std::move(terminal_callback),
                              created_ns));
    }

    NpuUrmaTask(const NpuUrmaTask&) = delete;
    NpuUrmaTask& operator=(const NpuUrmaTask&) = delete;

    [[nodiscard]] const Request& request() const { return request_; }

    // Slices must be added before seal(). Workers may begin processing only
    // after sealing, which prevents an early completion from finalizing a task
    // while its remaining slices are still being constructed.
    NpuUrmaSlice::Ptr addSlice(NpuUrmaSliceSpec spec, uint64_t created_ns = 0) {
        NpuUrmaSlice::Ptr slice;
        bool cancel = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (sealed_) return nullptr;
            slice = NpuUrmaSlice::Ptr(new NpuUrmaSlice(next_slice_id_++, std::move(spec),
                                             weak_from_this(), created_ns));
            slices_.push_back(slice);
            cancel = cancel_requested_.load(std::memory_order_acquire);
        }
        if (cancel) slice->requestCancellation(created_ns);
        return slice;
    }

    bool seal() {
        TerminalCallback callback;
        TransferStatus final_status{};
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (sealed_) return false;
            sealed_ = true;
            notify = maybeFinalizeLocked(final_status, callback);
        }
        if (notify && callback) callback(final_status);
        return true;
    }

    // Returns the number of slices canceled before reaching the adapter. Any
    // posting/posted slices remain pending until their attempts resolve.
    size_t requestCancellation(uint64_t now_ns = 0) {
        cancel_requested_.store(true, std::memory_order_release);
        std::vector<NpuUrmaSlice::Ptr> slices;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (isTerminal(status_.s)) return 0;
            slices = slices_;
        }
        size_t canceled = 0;
        for (const auto& slice : slices) {
            if (slice->requestCancellation(now_ns)) ++canceled;
        }
        return canceled;
    }

    [[nodiscard]] bool cancellationRequested() const {
        return cancel_requested_.load(std::memory_order_acquire);
    }

    [[nodiscard]] TransferStatus transferStatus() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return status_;
    }

    [[nodiscard]] NpuUrmaTaskSnapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return NpuUrmaTaskSnapshot{status_,
                              request_.length,
                              slices_.size(),
                              resolved_slice_ids_.size(),
                              slices_.size() - resolved_slice_ids_.size(),
                              successful_slices_,
                              sealed_,
                              cancel_requested_.load(std::memory_order_acquire),
                              created_ns_,
                              request_.deadline_ns,
                              terminal_ns_};
    }

    [[nodiscard]] std::vector<NpuUrmaSlice::Ptr> slices() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return slices_;
    }

   private:
    friend class NpuUrmaSlice;

    NpuUrmaTask(Request request, TerminalCallback terminal_callback,
           uint64_t created_ns)
        : request_(std::move(request)),
          created_ns_(created_ns == 0 ? steadyNowNs() : created_ns),
          terminal_callback_(std::move(terminal_callback)) {}

    static int terminalSeverity(TransferStatusEnum status) {
        switch (status) {
            case INVALID:
                return 4;
            case FAILED:
                return 3;
            case TIMEOUT:
                return 2;
            case CANCELED:
                return 1;
            default:
                return 0;
        }
    }

    void onSliceTerminal(uint64_t slice_id, TransferStatusEnum status,
                         size_t bytes) {
        TerminalCallback callback;
        TransferStatus final_status{};
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!resolved_slice_ids_.insert(slice_id).second) return;
            if (std::numeric_limits<size_t>::max() - status_.transferred_bytes <
                bytes) {
                status_.transferred_bytes = std::numeric_limits<size_t>::max();
            } else {
                status_.transferred_bytes += bytes;
            }
            if (status == COMPLETED) {
                ++successful_slices_;
            } else if (terminalSeverity(status) >
                       terminalSeverity(aggregate_error_)) {
                aggregate_error_ = status;
            }
            notify = maybeFinalizeLocked(final_status, callback);
        }
        if (notify && callback) callback(final_status);
    }

    bool maybeFinalizeLocked(TransferStatus& final_status,
                             TerminalCallback& callback) {
        if (!sealed_ || terminal_notified_ ||
            resolved_slice_ids_.size() != slices_.size()) {
            return false;
        }

        if (slices_.empty() || successful_slices_ == slices_.size()) {
            status_.s = COMPLETED;
        } else {
            status_.s = aggregate_error_ == PENDING ? FAILED : aggregate_error_;
        }
        terminal_notified_ = true;
        terminal_ns_ = steadyNowNs();
        final_status = status_;
        callback = std::move(terminal_callback_);
        return true;
    }

    const Request request_;
    const uint64_t created_ns_;
    mutable std::mutex mutex_;
    std::vector<NpuUrmaSlice::Ptr> slices_;
    std::unordered_set<uint64_t> resolved_slice_ids_;
    uint64_t next_slice_id_{1};
    size_t successful_slices_{0};
    TransferStatusEnum aggregate_error_{PENDING};
    TransferStatus status_{PENDING, 0};
    std::atomic<bool> cancel_requested_{false};
    bool sealed_{false};
    bool terminal_notified_{false};
    uint64_t terminal_ns_{0};
    TerminalCallback terminal_callback_;
};

inline bool NpuUrmaCompletionToken::valid() const {
    return slice != nullptr && attempt.valid();
}

inline bool NpuUrmaCompletionToken::markPosted(uint64_t now_ns) const {
    return valid() && slice->markPosted(attempt, now_ns);
}

inline NpuUrmaAttemptResolution NpuUrmaCompletionToken::resolve(
    TransferStatusEnum outcome, size_t transferred_bytes, bool retryable,
    uint64_t now_ns) const {
    if (!valid()) return NpuUrmaAttemptResolution::kIgnored;
    return slice->resolveAttempt(attempt, outcome, transferred_bytes, retryable,
                                 now_ns);
}

inline void NpuUrmaSlice::notifyTaskTerminal(TransferStatusEnum status,
                                        size_t bytes) {
    if (auto task = task_.lock()) task->onSliceTerminal(id_, status, bytes);
}

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_SLICE_H_
