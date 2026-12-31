// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The buffer of a request slot, and what a server may still do with it.
#ifndef VERB_S3_SLOT_BUFFER_H_
#define VERB_S3_SLOT_BUFFER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "buffer.h"
#include "program_buffer.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_message.h"
#include "source.h"

namespace verb_s3 {

// Holds one buffer that many requests use, one after the other. An RDMA request
// exposes it: from then on the server may read or write it at any time, until
// it says that it is done, or until the buffer is retired (see buffer.h). An
// exposed buffer must never be used for another request.
//
// A task can have a buffer of its own, see ProgramBuffer. The slot has it from
// StartTask() to EndTask(), and the requests of the task use that memory in
// place of the slot's. Requests by RDMA can't do that if it isn't registered
// with `rdma`, and no longer after one of them failed. Then the slot's own
// buffer carries the payload, and this copies between the two.
//
// Belongs to one thread at a time.
class SlotBuffer {
 public:
  // Without `rdma`, which must outlive this, the buffer is only for HTTP.
  // Allocates nothing yet.
  SlotBuffer(size_t size, Rdma* rdma) : size_(size), rdma_(rdma) {}
  SlotBuffer(const SlotBuffer&) = delete;
  SlotBuffer& operator=(const SlotBuffer&) = delete;

  // Makes a buffer if there is none: at first, and after the last one had to be
  // retired. Throws Error.
  void Allocate();

  // Returns the slot's own buffer, or null if there is none.
  char* data() const { return buffer_ ? buffer_->data() : nullptr; }
  // Returns the most that a request can move with the slot's own buffer.
  size_t capacity() const { return buffer_ ? size_ : 0; }
  // Returns the same for a slot that has its buffer, or can get it.
  size_t size() const { return size_; }
  bool HasHugePages() const { return buffer_ && buffer_->HasHugePages(); }

  // Takes the buffer of a task that has one of its own. No task may be left
  // from before, and this one must not need more than size() bytes. Throws
  // Error if another task has that buffer.
  void StartTask(const Task& task);

  // Returns what the next request of the task has to carry. For a download by
  // RDMA, it also stamps the buffer, so that MissingDataProblem() can work. The
  // server has to reach the buffer through the NIC with this index. Throws
  // Error if the payload can't be described to the server, or if the task
  // needs the slot's own buffer and there is no memory for it.
  Payload PayloadFor(const Task& task, Transport transport, size_t nic_index);

  // Notes that a server can have the token of the last payload.
  void Expose() { exposed_ = true; }
  // Notes that the server is done with it, and that all of the payload is
  // there. A download that went to the slot's buffer in place of the task's
  // own is copied to that one.
  void EndExposure(const Task& task);

  // Returns what speaks against the claim of the server that it wrote `size`
  // bytes by RDMA, or an empty string.
  std::string MissingDataProblem(size_t size) const;

  // Gives up the buffer if it is exposed. Throws Error if the server can still
  // reach the memory, which then stays as it is until the program ends. Of a
  // task's own buffer, only the registration ends.
  void RetireIfExposed();
  // Does the same, but puts another buffer in its place, with the same first
  // `kept_bytes`. In place of the task's own buffer, that is the slot's. Throws
  // Error if that isn't possible.
  void ReplaceIfExposed(size_t kept_bytes);

  // Gives the buffer of the task back if it has one of its own, and before
  // that ends the access of servers to it if it is exposed. From then on other
  // tasks can have that buffer. Throws Error if a server can still reach it.
  // It is given back also then.
  void EndTask();

 private:
  // Returns true if the payload of the task lies in its own buffer.
  bool UsesTaskBuffer() const { return lent_ != nullptr && !copies_; }
  // Returns the memory of the payload.
  char* payload() const { return UsesTaskBuffer() ? lent_->data() : data(); }

  const size_t size_;
  Rdma* const rdma_;
  // The slot's own.
  std::unique_ptr<TransferBuffer> buffer_;
  // The buffer of the task, from StartTask() to EndTask(). Null if it has none
  // of its own.
  ProgramBuffer* lent_ = nullptr;
  // True if the task has a buffer of its own, but the slot's carries its
  // payload.
  bool copies_ = false;
  // Whether a server can have a token for the memory of the last payload.
  bool exposed_ = false;
  // That of the stamps for the last download, see arrival.h.
  uint64_t stamp_seed_ = 0;
};

}  // namespace verb_s3

#endif  // VERB_S3_SLOT_BUFFER_H_
