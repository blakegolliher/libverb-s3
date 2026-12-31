// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "slot_buffer.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "arrival.h"
#include "buffer.h"
#include "program_buffer.h"
#include "protocol.h"
#include "s3_message.h"
#include "source.h"
#include "util.h"

namespace verb_s3 {

void SlotBuffer::Allocate() {
  if (!buffer_) {
    buffer_ = std::make_unique<TransferBuffer>(size_, rdma_);
  }
}

void SlotBuffer::StartTask(const Task& task) {
  if (task.buffer != nullptr) {
    task.buffer->Take();
    lent_ = task.buffer;
  }
}

Payload SlotBuffer::PayloadFor(const Task& task, Transport transport,
                               size_t nic_index) {
  if (task.direction == Direction::kNone) {
    return NoPayload{};
  }
  // There is nothing to move in an empty object.
  const bool uses_rdma = transport == Transport::kRdma && task.size > 0;
  if (uses_rdma && UsesTaskBuffer() && !lent_->AllowsRdma(rdma_)) {
    copies_ = true;
  }
  if (copies_) {
    Allocate();
    if (task.direction == Direction::kUpload) {
      std::memcpy(data(), lent_->data(), task.size);
    }
  }
  char* const memory = payload();
  if (uses_rdma) {
    if (task.direction == Direction::kDownload) {
      stamp_seed_ = StampBuffer(memory, task.size);
    }
    return RdmaTransfer{UsesTaskBuffer() ? lent_->Token(task.size, nic_index)
                                         : buffer_->Token(task.size, nic_index),
                        task.size};
  }
  if (task.direction == Direction::kUpload) {
    return HttpUpload{memory, task.size};
  }
  return HttpDownload{memory, task.size};
}

void SlotBuffer::EndExposure(const Task& task) {
  exposed_ = false;
  if (copies_ && task.direction == Direction::kDownload) {
    std::memcpy(lent_->data(), data(), task.size);
  }
}

std::string SlotBuffer::MissingDataProblem(size_t size) const {
  const size_t unchanged = UnchangedStamps(payload(), size, stamp_seed_);
  if (unchanged == 0) {
    return "";
  }
  if (size < kStampSize) {  // Then the data can be equal to it by chance.
    return "these few bytes can't be told apart from missing data";
  }
  return StrFormat(
      "the server reported success, but data seems to be missing: %zu stamps "
      "in the buffer are still there",
      unchanged);
}

void SlotBuffer::RetireIfExposed() {
  if (!std::exchange(exposed_, false)) {
    return;
  }
  if (UsesTaskBuffer()) {
    lent_->EndAccess();
  } else {
    TransferBuffer::Retire(std::move(buffer_));
  }
}

void SlotBuffer::ReplaceIfExposed(size_t kept_bytes) {
  if (!exposed_) {
    return;
  }
  if (UsesTaskBuffer()) {
    // A program's buffer can't be replaced, so the slot's own carries the next
    // attempts. It is registered before the other registration ends, like the
    // new buffer below. PayloadFor() copies what an upload needs.
    Allocate();
    RetireIfExposed();
    copies_ = true;
    return;
  }
  // The old registration still exists while the new one is made, so the NIC
  // can't give both the same key.
  auto fresh = std::make_unique<TransferBuffer>(size_, rdma_);
  std::memcpy(fresh->data(), data(), kept_bytes);
  RetireIfExposed();
  buffer_ = std::move(fresh);
}

void SlotBuffer::EndTask() {
  ProgramBuffer* const buffer = std::exchange(lent_, nullptr);
  if (buffer == nullptr) {
    return;
  }
  const bool is_exposed = !copies_ && std::exchange(exposed_, false);
  copies_ = false;
  try {
    if (is_exposed) {
      buffer->EndAccess();
    }
  } catch (...) {
    buffer->GiveBack();
    throw;
  }
  buffer->GiveBack();
}

}  // namespace verb_s3
