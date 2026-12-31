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

#include "loopback_hcomm_adapter.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace mooncake {
namespace tent {
namespace npu_urma {
namespace {

std::atomic<uint64_t> g_read_requests{0};
std::atomic<uint64_t> g_write_requests{0};
std::atomic<uint64_t> g_bytes{0};
std::atomic<uint64_t> g_post_calls{0};
std::atomic<uint64_t> g_max_post_batch{0};
std::atomic<uint64_t> g_poll_calls{0};
std::atomic<uint64_t> g_fence_calls{0};
std::atomic<uint64_t> g_next_channel_id{1};

bool envEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

uint64_t envUnsigned(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') return 0;
    return static_cast<uint64_t>(std::strtoull(value, nullptr, 10));
}

class LoopbackContext final : public Context {
   public:
    [[nodiscard]] bool valid() const noexcept override { return true; }
    [[nodiscard]] uint16_t listenPort() const noexcept override { return 0; }
};

class LoopbackChannel final : public Channel {
   public:
    explicit LoopbackChannel(uint64_t id) : id_(id) {}

    [[nodiscard]] bool valid() const noexcept override { return alive_; }
    [[nodiscard]] uint64_t id() const noexcept override { return id_; }

    [[nodiscard]] std::mutex& mutex() noexcept { return mutex_; }
    [[nodiscard]] std::deque<uint64_t>& tokens() noexcept { return tokens_; }
    [[nodiscard]] uint32_t driveCalls() const noexcept { return drive_calls_; }
    void recordDrive() noexcept { ++drive_calls_; }
    void markDestroyed() noexcept { alive_ = false; }

   private:
    const uint64_t id_;
    std::atomic<bool> alive_{true};
    std::mutex mutex_;
    std::deque<uint64_t> tokens_;
    uint32_t drive_calls_{0};
};

class LoopbackMemHandle final : public MemHandle {
   public:
    LoopbackMemHandle(uint64_t address, uint64_t length)
        : address_(address), length_(length) {}

    [[nodiscard]] bool valid() const noexcept override { return true; }
    [[nodiscard]] uint64_t address() const noexcept override {
        return address_;
    }
    [[nodiscard]] uint64_t length() const noexcept override { return length_; }

   private:
    const uint64_t address_;
    const uint64_t length_;
};

class LoopbackHcommAdapter final : public HcommAdapter {
   public:
    [[nodiscard]] bool available() const noexcept override { return true; }

    Status initialize() override { return Status::OK(); }
    Status shutdown() override { return Status::OK(); }

    Status openEndpoint(const EndpointSpec& spec,
                        ContextPtr& context) override {
        if (spec.protocol != kProtocolUbCtp) {
            return Status::NotImplemented(
                "loopback adapter only speaks UB CTP" LOC_MARK);
        }
        context = std::make_shared<LoopbackContext>();
        return Status::OK();
    }

    Status closeEndpoint(ContextPtr& context) override {
        context.reset();
        return Status::OK();
    }

    Status listenPort(const ContextPtr& context, uint16_t& port) override {
        if (!context) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        port = context->listenPort();
        return Status::OK();
    }

    Status limits(const ContextPtr& context, Limits& limits) override {
        if (!context) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        limits.max_write_size = 0;
        limits.max_read_size = 0;
        return Status::OK();
    }

    Status registerMemory(const ContextPtr& context, uint64_t address,
                          uint64_t length, bool, const std::string&,
                          MemHandlePtr& handle) override {
        if (!context) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        if (address == 0 || length == 0) {
            return Status::InvalidArgument(
                "memory registration needs a non-empty range" LOC_MARK);
        }
        handle = std::make_shared<LoopbackMemHandle>(address, length);
        return Status::OK();
    }

    Status unregisterMemory(MemHandlePtr& handle) override {
        handle.reset();
        return Status::OK();
    }

    Status createChannels(const ContextPtr& context,
                          const std::vector<ChannelSpec>& specs,
                          std::vector<ChannelPtr>& channels) override {
        if (!context) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        for (const auto& spec : specs) {
            if (spec.name.empty()) {
                return Status::InvalidArgument(
                    "channelName must not be empty" LOC_MARK);
            }
            channels.push_back(std::make_shared<LoopbackChannel>(
                g_next_channel_id.fetch_add(1, std::memory_order_relaxed)));
        }
        return Status::OK();
    }

    Status driveChannels(const std::vector<ChannelPtr>& channels,
                         std::vector<ChannelStatus>& statuses) override {
        statuses.assign(channels.size(), ChannelStatus{});
        for (size_t i = 0; i < channels.size(); ++i) {
            auto* channel = dynamic_cast<LoopbackChannel*>(channels[i].get());
            if (channel == nullptr) {
                return Status::InvalidArgument("invalid channel" LOC_MARK);
            }
            channel->recordDrive();
            if (envEnabled(mock::kFailHandshakeEnv)) {
                statuses[i].failed = true;
                statuses[i].native = 2;
                continue;
            }
            // The first drive reports "connecting" so the caller's state
            // machine is exercised; the second one reports ready.
            if (channel->driveCalls() < 2) {
                statuses[i].connecting = true;
                statuses[i].native = 1;
            } else {
                statuses[i].ready = true;
                statuses[i].native = 0;
            }
        }
        return Status::OK();
    }

    Status destroyChannels(std::vector<ChannelPtr>& channels) override {
        std::vector<ChannelPtr> remaining;
        Status first_error = Status::OK();
        for (auto& channel : channels) {
            auto* loopback = dynamic_cast<LoopbackChannel*>(channel.get());
            if (loopback == nullptr) {
                channel.reset();
                continue;
            }
            if (envEnabled(mock::kFailDestroyEnv)) {
                if (first_error.ok()) {
                    first_error = Status::InternalError(
                        "injected channel destroy failure" LOC_MARK);
                }
                remaining.push_back(std::move(channel));
                continue;
            }
            loopback->markDestroyed();
            channel.reset();
        }
        channels = std::move(remaining);
        return first_error;
    }

    Status post(const ChannelPtr& channel, const std::vector<Xfer>& xfers,
                size_t& posted) override {
        posted = 0;
        auto* loopback = dynamic_cast<LoopbackChannel*>(channel.get());
        if (loopback == nullptr || !loopback->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        for (const auto& xfer : xfers) {
            if (xfer.token == 0 || xfer.length == 0) {
                return Status::InvalidArgument(
                    "xfer needs a non-zero token and length" LOC_MARK);
            }
        }
        if (envEnabled(mock::kFailPostEnv)) {
            return Status::TooManyRequests("injected post failure" LOC_MARK);
        }

        g_post_calls.fetch_add(1, std::memory_order_relaxed);
        uint64_t expected = g_max_post_batch.load(std::memory_order_relaxed);
        while (expected < xfers.size() &&
               !g_max_post_batch.compare_exchange_weak(
                   expected, xfers.size(), std::memory_order_relaxed)) {
        }

        std::lock_guard<std::mutex> lock(loopback->mutex());
        for (const auto& xfer : xfers) {
            if (xfer.op == Op::kWrite) {
                std::memmove(reinterpret_cast<void*>(xfer.remote_addr),
                             reinterpret_cast<const void*>(xfer.local_addr),
                             xfer.length);
                g_write_requests.fetch_add(1, std::memory_order_relaxed);
            } else {
                std::memmove(reinterpret_cast<void*>(xfer.local_addr),
                             reinterpret_cast<const void*>(xfer.remote_addr),
                             xfer.length);
                g_read_requests.fetch_add(1, std::memory_order_relaxed);
            }
            g_bytes.fetch_add(xfer.length, std::memory_order_relaxed);
            ++posted;
            loopback->tokens().push_back(xfer.token);
        }
        return Status::OK();
    }

    Status poll(const ChannelPtr& channel,
                std::vector<Completed>& completed) override {
        g_poll_calls.fetch_add(1, std::memory_order_relaxed);
        auto* loopback = dynamic_cast<LoopbackChannel*>(channel.get());
        if (loopback == nullptr || !loopback->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        if (envEnabled(mock::kFailDrainEnv)) {
            // No drain guarantee: tokens stay queued.
            return Status::TimedOut("injected drain failure" LOC_MARK);
        }
        const uint64_t limit = envUnsigned(mock::kPollLimitEnv);
        const int32_t native_status =
            envEnabled(mock::kCompletionErrorEnv) ? 17 : 0;
        std::lock_guard<std::mutex> lock(loopback->mutex());
        uint64_t produced = 0;
        while (!loopback->tokens().empty() &&
               (limit == 0 || produced < limit)) {
            completed.push_back(
                Completed{loopback->tokens().front(), native_status});
            loopback->tokens().pop_front();
            ++produced;
        }
        return Status::OK();
    }

    Status fence(const ChannelPtr& channel) override {
        g_fence_calls.fetch_add(1, std::memory_order_relaxed);
        auto* loopback = dynamic_cast<LoopbackChannel*>(channel.get());
        if (loopback == nullptr || !loopback->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        if (envEnabled(mock::kFailFenceEnv)) {
            return Status::TimedOut("injected fence failure" LOC_MARK);
        }
        return Status::OK();
    }
};

}  // namespace

std::shared_ptr<HcommAdapter> createLoopbackHcommAdapter() {
    return std::make_shared<LoopbackHcommAdapter>();
}

namespace mock {

bool loopbackRequested() { return envEnabled(kLoopbackEnv); }

LoopbackStats loopbackStats() {
    LoopbackStats stats;
    stats.read_requests = g_read_requests.load(std::memory_order_relaxed);
    stats.write_requests = g_write_requests.load(std::memory_order_relaxed);
    stats.bytes = g_bytes.load(std::memory_order_relaxed);
    stats.post_calls = g_post_calls.load(std::memory_order_relaxed);
    stats.max_post_batch = g_max_post_batch.load(std::memory_order_relaxed);
    stats.poll_calls = g_poll_calls.load(std::memory_order_relaxed);
    stats.fence_calls = g_fence_calls.load(std::memory_order_relaxed);
    return stats;
}

void resetLoopbackStats() {
    g_read_requests.store(0, std::memory_order_relaxed);
    g_write_requests.store(0, std::memory_order_relaxed);
    g_bytes.store(0, std::memory_order_relaxed);
    g_post_calls.store(0, std::memory_order_relaxed);
    g_max_post_batch.store(0, std::memory_order_relaxed);
    g_poll_calls.store(0, std::memory_order_relaxed);
    g_fence_calls.store(0, std::memory_order_relaxed);
}

}  // namespace mock
}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake
