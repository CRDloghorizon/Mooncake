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

#include "tent/transport/npu_urma/completion.h"

#include <algorithm>
#include <utility>

namespace mooncake::tent::npu_urma {

void NpuUrmaCompletion::addChannel(const ChannelPtr& channel) {
    if (!channel) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.channel == channel) return;
    }
    entries_.push_back(Entry{channel, 0});
}

void NpuUrmaCompletion::removeChannel(const ChannelPtr& channel) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&](const Entry& entry) {
                                      return entry.channel == channel;
                                  }),
                   entries_.end());
    if (cursor_ >= entries_.size()) cursor_ = 0;
}

void NpuUrmaCompletion::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    cursor_ = 0;
}

void NpuUrmaCompletion::addOutstanding(const ChannelPtr& channel,
                                       size_t xfers) {
    if (!channel || xfers == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : entries_) {
        if (entry.channel == channel) {
            entry.outstanding += xfers;
            return;
        }
    }
    entries_.push_back(Entry{channel, xfers});
}

Status NpuUrmaCompletion::drain(const std::shared_ptr<HcommAdapter>& adapter,
                                std::vector<Completed>& completed,
                                size_t& drained_channels) {
    drained_channels = 0;
    if (!adapter) {
        return Status::InvalidArgument("missing adapter" LOC_MARK);
    }

    std::vector<ChannelPtr> candidates;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.empty()) return Status::OK();
        candidates.reserve(entries_.size());
        for (size_t i = 0; i < entries_.size(); ++i) {
            const size_t index = (cursor_ + i) % entries_.size();
            if (entries_[index].outstanding > 0) {
                candidates.push_back(entries_[index].channel);
            }
        }
        cursor_ = (cursor_ + 1) % entries_.size();
    }

    Status first_error = Status::OK();
    for (const auto& channel : candidates) {
        std::vector<Completed> channel_completed;
        auto status = adapter->poll(channel, channel_completed);
        if (!status.ok()) {
            // Keep the outstanding count: the channel was not drained, so its
            // tokens and buffers must stay alive.
            if (first_error.ok()) first_error = status;
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& entry : entries_) {
                if (entry.channel == channel) {
                    entry.outstanding =
                        channel_completed.size() >= entry.outstanding
                            ? 0
                            : entry.outstanding - channel_completed.size();
                    break;
                }
            }
        }
        completed.insert(completed.end(), channel_completed.begin(),
                         channel_completed.end());
        ++drained_channels;
    }
    return first_error;
}

size_t NpuUrmaCompletion::outstanding() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t total = 0;
    for (const auto& entry : entries_) total += entry.outstanding;
    return total;
}

std::vector<ChannelPtr> NpuUrmaCompletion::channels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ChannelPtr> result;
    result.reserve(entries_.size());
    for (const auto& entry : entries_) result.push_back(entry.channel);
    return result;
}

bool NpuUrmaCompletion::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.empty();
}

}  // namespace mooncake::tent::npu_urma
