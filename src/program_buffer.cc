// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "program_buffer.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>

#include "buffer.h"
#include "rdma.h"
#include "util.h"

namespace verb_s3 {

ProgramBuffer::ProgramBuffer(size_t size, Rdma* rdma)
    : size_(RoundUp(std::max<size_t>(size, 1), kHugePageSize)),
      rdma_(rdma),
      buffer_(std::make_unique<TransferBuffer>(size_, rdma)) {}

ProgramBuffer::~ProgramBuffer() {
  if (must_retire_) {
    TransferBuffer::RetireOrKeep(std::move(buffer_));
  }
}

void ProgramBuffer::Take() {
  if (has_task_.exchange(true)) {
    throw Error("a task got a buffer that another task still has");
  }
}

void ProgramBuffer::EndAccess() {
  // First, because that holds even more if the next step fails.
  must_retire_ = true;
  buffer_->EndAccess();
}

}  // namespace verb_s3
