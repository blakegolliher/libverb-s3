// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// A buffer that a program keeps, in place of one that belongs to an engine.
#ifndef VERB_S3_PROGRAM_BUFFER_H_
#define VERB_S3_PROGRAM_BUFFER_H_

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

#include "buffer.h"
#include "rdma.h"

namespace verb_s3 {

// Memory for the payload of a request that belongs to a program, and not to a
// slot of an engine. A task names it in Task::buffer. Then a request by RDMA
// moves the data straight between the server and this memory, and nothing is
// copied: an upload sends what the program wrote there, and a download stays
// there for as long as the program keeps the buffer.
//
// Example, for a download:
//
//   ProgramBuffer buffer(size, session.rdma());
//   In Source::Next():    task.buffer = &buffer;
//   In Source::Finish():  buffer.data() has the object.
//
// One task at a time can have a buffer: from Source::Next() until the engine
// calls Finish(), Tolerate() or Abandoned() for the task, or until its run has
// ended. In that time only the calls of the source may touch the memory, and
// the buffer must not be destroyed.
//
// A server that got a token for the buffer may use it later, if its request
// failed or was abandoned. So after such a request the engine ends the
// registration for good, and AllowsRdma() is false from then on. The memory
// and what is in it stay. Tasks can go on using the buffer: their data then
// moves through a buffer of the engine, which copies it.
//
// Belongs to one thread at a time.
class ProgramBuffer {
 public:
  // Makes zeroed memory of at least `size` bytes, of huge pages if there are
  // any. With `rdma`, which must outlive this, it registers the memory there,
  // as much of it as a token can describe. Without `rdma`, or for an engine
  // that has another one, the buffer is as after a failed request. Throws
  // Error.
  ProgramBuffer(size_t size, Rdma* rdma);
  ProgramBuffer(const ProgramBuffer&) = delete;
  ProgramBuffer& operator=(const ProgramBuffer&) = delete;
  // After a failed request by RDMA, the addresses of the memory stay reserved
  // until the program ends, see buffer.h. That takes no memory.
  ~ProgramBuffer();

  char* data() const { return buffer_->data(); }
  // Returns how many bytes there are: what was asked for, or more, because the
  // memory consists of whole huge pages. It is aligned like a buffer of the
  // engine, see Source.
  size_t size() const { return size_; }
  bool HasHugePages() const { return buffer_->HasHugePages(); }
  // Returns true if requests by RDMA can use the memory itself.
  bool AllowsRdma() const { return !must_retire_ && buffer_->IsRegistered(); }

 private:
  // The slot of the task that has the buffer. Only it uses what follows.
  friend class SlotBuffer;

  // Notes that a task has the buffer now. Throws Error if another one has it.
  void Take();
  // Notes that no task has it any more.
  void GiveBack() { has_task_ = false; }
  // Returns true if the requests of an engine with this `rdma` can use the
  // memory itself.
  bool AllowsRdma(const Rdma* rdma) const {
    return rdma != nullptr && rdma == rdma_ && AllowsRdma();
  }
  // Returns the token for the first `size` bytes, see TransferBuffer. Only if
  // AllowsRdma(). Throws Error.
  std::string Token(size_t size, size_t nic_index) const {
    return buffer_->Token(size, nic_index);
  }
  // Ends the registration for good, after a request by RDMA that failed or was
  // abandoned. Throws Error if a server may still use the memory.
  void EndAccess();

  const size_t size_;
  const Rdma* const rdma_;
  // Null only in the destructor.
  std::unique_ptr<TransferBuffer> buffer_;
  // True once a server may use a token of the buffer later. Then no request by
  // RDMA may use it again, and its addresses must not come back.
  bool must_retire_ = false;
  // Tasks of other threads may ask for it.
  std::atomic<bool> has_task_{false};
};

}  // namespace verb_s3

#endif  // VERB_S3_PROGRAM_BUFFER_H_
