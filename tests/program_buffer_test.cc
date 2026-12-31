// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Tasks whose payload lies in a buffer of the program, against a fake store
// and a fake NIC.
#include "program_buffer.h"

#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "buffer.h"
#include "engine.h"
#include "plan.h"
#include "protocol.h"
#include "s3_config.h"
#include "s3_message.h"
#include "source.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verb_s3 {
namespace {

// By key, their contents.
using Objects = std::map<std::string, std::string>;

// One object, and the buffer that the program has for it. Without one, the
// object moves through a buffer of the engine.
struct Item {
  std::string key;
  std::string data;
  ProgramBuffer* buffer = nullptr;
};

// Uploads or downloads the items, one request for each.
class ItemSource : public Source {
 public:
  // The buffers of the items must outlive the runs with this.
  ItemSource(Direction direction, std::vector<Item> items)
      : direction_(direction), items_(std::move(items)) {}

  // Runs when the source hears that a task has ended: in Finish() and in
  // Tolerate().
  void set_on_end(std::function<void()> on_end) { on_end_ = std::move(on_end); }
  // Whether a request that failed for good ends the run. At first it doesn't.
  void set_ends_run_on_failure(bool ends_run) {
    ends_run_on_failure_ = ends_run;
  }

  bool UsesBuffers() const override {
    return std::any_of(items_.begin(), items_.end(),
                       [](const Item& item) { return item.buffer == nullptr; });
  }

  bool Next(Task& task, char* buffer) override {
    const size_t index = next_++;
    if (index >= items_.size()) {
      return false;
    }
    const Item& item = items_[index];
    engine_buffers_ += buffer != nullptr ? 1U : 0U;
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = item.key;
    task.direction = direction_;
    task.size = item.data.size();
    task.item = index;
    task.buffer = item.buffer;
    if (direction_ == Direction::kUpload) {
      std::copy(item.data.begin(), item.data.end(),
                item.buffer != nullptr ? item.buffer->data() : buffer);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    const Item& item = items_[task.item];
    EXPECT(item.buffer == nullptr || buffer == item.buffer->data());
    if (direction_ == Direction::kDownload) {
      EXPECT(std::string(buffer, task.size) == item.data);
    }
    ++finished_;
    if (on_end_) {
      on_end_();
    }
    return FinishAction::kComplete;
  }

  bool Tolerate(const Task& /*task*/, const S3Response& /*response*/,
                const std::string& /*problem*/) override {
    ++tolerated_;
    if (on_end_) {
      on_end_();
    }
    return !ends_run_on_failure_;
  }

  size_t finished() const { return finished_; }
  size_t tolerated() const { return tolerated_; }
  // Returns how often Next() got a buffer of the engine.
  size_t engine_buffers() const { return engine_buffers_; }

 private:
  const Direction direction_;
  const std::vector<Item> items_;
  std::function<void()> on_end_;
  bool ends_run_on_failure_ = false;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> finished_{0};
  std::atomic<size_t> tolerated_{0};
  std::atomic<size_t> engine_buffers_{0};
};

// Returns a configuration for so many requests of up to 1 MiB at the same
// time, on one thread, with buffers only where a task needs one.
EngineConfig MakeConfig(int concurrency) {
  EngineConfig config;
  config.buffer_plan.threads = 1;
  config.buffer_plan.concurrency = concurrency;
  config.buffer_plan.request_size = kMib;
  config.allocates_all_buffers = false;
  config.retry_delay = testing::RetryAlmostAtOnce;
  return config;
}

uint64_t AddressOf(const ProgramBuffer& buffer) {
  return reinterpret_cast<uintptr_t>(buffer.data());
}

TokenInfo TokenOf(const StoreRequest& request) {
  return ParseToken(request.Header(kRdmaTokenHeader)).value();
}

// Returns true if nothing can be mapped at these addresses.
bool AreTaken(void* address, size_t size) {
  constexpr int kFlags =
      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE;
  void* const mapped = mmap(address, size, PROT_NONE, kFlags, -1, 0);
  if (mapped == MAP_FAILED) {
    return true;
  }
  munmap(mapped, size);
  // A kernel that doesn't know the flag maps it elsewhere.
  return mapped != address;
}

// Answers the first requests with 503, and uses the token of the very first
// one when the next request comes.
class LateServer {
 public:
  // The NIC must outlive this.
  LateServer(Direction direction, FakeNic* nic, size_t failures)
      : direction_(direction), nic_(*nic), failures_left_(failures) {}
  LateServer(const LateServer&) = delete;
  LateServer& operator=(const LateServer&) = delete;

  Fault Serve(const StoreRequest& request) {
    const std::lock_guard lock(mutex_);
    Fault fault;
    if (!lost_) {
      lost_ = TokenOf(request);
    }
    if (failures_left_ > 0) {
      --failures_left_;
      fault.apply = false;
      fault.reply = EmptyReply(503);
    } else if (!late_bytes_) {
      late_bytes_ = direction_ == Direction::kUpload
                        ? nic_.Read(*lost_).size()
                        : nic_.Write(*lost_, "late");
    }
    return fault;
  }

  // Returns how many bytes it still moved with the first token. Throws an
  // exception if it never tried.
  size_t late_bytes() const {
    const std::lock_guard lock(mutex_);
    return late_bytes_.value();
  }

 private:
  const Direction direction_;
  FakeNic& nic_;
  // Guards everything below.
  mutable std::mutex mutex_;
  size_t failures_left_;
  std::optional<TokenInfo> lost_;
  std::optional<size_t> late_bytes_;
};

// Moves many small objects with a few buffers, which go from task to task.
class PoolSource : public Source {
 public:
  // The buffers must outlive the runs with this.
  PoolSource(Direction direction, size_t objects,
             std::vector<ProgramBuffer*> buffers)
      : direction_(direction), objects_(objects), free_(std::move(buffers)) {}

  // Returns what the object with this number consists of.
  static std::string DataOf(size_t number) {
    return "object " + std::to_string(number) + " of the pool";
  }

  bool UsesBuffers() const override { return false; }

  bool Next(Task& task, char* /*buffer*/) override {
    const std::lock_guard lock(mutex_);
    if (next_ == objects_ || free_.empty()) {
      EXPECT(next_ == objects_);  // There is a buffer for every slot.
      return false;
    }
    const std::string data = DataOf(next_);
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(next_);
    task.direction = direction_;
    task.size = data.size();
    task.item = next_++;
    task.buffer = free_.back();
    free_.pop_back();
    if (direction_ == Direction::kUpload) {
      std::copy(data.begin(), data.end(), task.buffer->data());
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    EXPECT(direction_ == Direction::kUpload ||
           std::string(buffer, task.size) == DataOf(task.item));
    const std::lock_guard lock(mutex_);
    free_.push_back(task.buffer);
    ++finished_;
    return FinishAction::kComplete;
  }

  size_t finished() const {
    const std::lock_guard lock(mutex_);
    return finished_;
  }

 private:
  const Direction direction_;
  const size_t objects_;
  // Guards everything below.
  mutable std::mutex mutex_;
  std::vector<ProgramBuffer*> free_;
  size_t next_ = 0;
  size_t finished_ = 0;
};

TEST(PayloadMovesStraightBetweenServerAndBuffer) {
  FakeNic nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(2), &nic);
  EXPECT_EQ(nic.live_registrations(), 0U);
  ProgramBuffer first(kMib, &nic);
  ProgramBuffer second(kMib, &nic);
  const std::vector<Item> items = {{"a", "the first object", &first},
                                   {"b", "and the second", &second}};
  ItemSource upload(Direction::kUpload, items);
  engine.Run(upload);
  EXPECT(store.objects() ==
         Objects({{"a", "the first object"}, {"b", "and the second"}}));
  std::memset(first.data(), 0, first.size());
  std::memset(second.data(), 0, second.size());
  ItemSource download(Direction::kDownload, items);
  engine.Run(download);
  EXPECT_EQ(upload.finished() + download.finished(), 4U);
  EXPECT_EQ(std::string(first.data(), 16), "the first object");
  EXPECT_EQ(std::string(second.data(), 14), "and the second");
  EXPECT(first.AllowsRdma() && second.AllowsRdma());

  // Every token names the memory of the program, and the engine made none.
  EXPECT_EQ(store.log().size(), 4U);
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(TokenOf(request).address,
              AddressOf(request.key == "a" ? first : second));
  }
  EXPECT_EQ(upload.engine_buffers() + download.engine_buffers(), 0U);
  EXPECT_EQ(nic.live_registrations(), 2U);
}

// Moves one object with a buffer of the program, while the server answers so
// many requests with 503 before it serves one.
void ExpectDataAfterFailures(Direction direction, size_t failures) {
  const std::string data = "what it is all about";
  FakeNic nic;
  LateServer server(direction, &nic, failures);
  FakeStore store(&nic);
  store.Put("object", direction == Direction::kUpload ? "older" : data);
  store.set_faults(
      [&server](const StoreRequest& request) { return server.Serve(request); });
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(1), &nic);
  ProgramBuffer buffer(kMib, &nic);
  ItemSource source(direction, {{"object", data, &buffer}});
  EXPECT_EQ(engine.Run(source).retries.retries, failures);
  EXPECT_EQ(source.finished(), 1U);
  EXPECT_EQ(server.late_bytes(), 0U);
  EXPECT(!buffer.AllowsRdma());
  EXPECT_EQ(std::string(buffer.data(), data.size()), data);
  EXPECT_EQ(store.objects().at("object"), data);

  // Only the first attempt used the buffer of the program. The others went
  // through one of the engine, and the last of those is still registered.
  const std::vector<StoreRequest> log = store.log();
  EXPECT_EQ(log.size(), failures + 1);
  for (size_t i = 0; i < log.size(); ++i) {
    EXPECT_EQ(TokenOf(log[i]).address == AddressOf(buffer), i == 0);
  }
  EXPECT_EQ(nic.live_registrations(), 1U);
}

// The server of a failed request may use its token later. So the next attempt
// needs other memory, and the program still finds its data where it expects it.
TEST(FailedRequestEndsTheAccessAndKeepsTheData) {
  for (const Direction direction : {Direction::kUpload, Direction::kDownload}) {
    ExpectDataAfterFailures(direction, /*failures=*/1);
    ExpectDataAfterFailures(direction, /*failures=*/2);
  }
}

// Such a buffer still works, at the price of a copy.
TEST(BufferThatIsNotRegisteredCostsACopy) {
  FakeNic nic;
  FakeNic other_nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(1), &nic);
  ProgramBuffer plain(kMib, /*rdma=*/nullptr);
  ProgramBuffer foreign(kMib, &other_nic);
  EXPECT(!plain.AllowsRdma());
  const std::vector<Item> items = {{"a", "for a plain buffer", &plain},
                                   {"b", "and for a foreign one", &foreign}};
  ItemSource upload(Direction::kUpload, items);
  engine.Run(upload);
  EXPECT(store.objects() == Objects({{"a", "for a plain buffer"},
                                     {"b", "and for a foreign one"}}));
  std::memset(plain.data(), 0, plain.size());
  std::memset(foreign.data(), 0, foreign.size());
  ItemSource download(Direction::kDownload, items);
  engine.Run(download);
  EXPECT_EQ(std::string(plain.data(), 18), "for a plain buffer");
  EXPECT_EQ(std::string(foreign.data(), 21), "and for a foreign one");

  // The data moved by RDMA, through the one buffer of the engine.
  EXPECT_EQ(store.log().size(), 4U);
  for (const StoreRequest& request : store.log()) {
    const uint64_t address = TokenOf(request).address;
    EXPECT(address != AddressOf(plain) && address != AddressOf(foreign));
  }
  EXPECT_EQ(nic.live_registrations(), 1U);
}

TEST(TcpUsesTheBufferOfTheProgramItself) {
  const FakeStore store;
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(1), /*rdma=*/nullptr);
  ProgramBuffer buffer(kMib, /*rdma=*/nullptr);
  const std::vector<Item> items = {{"a", "one object", &buffer},
                                   {"b", "another one", &buffer}};
  ItemSource upload(Direction::kUpload, items);
  engine.Run(upload);
  EXPECT(store.objects() ==
         Objects({{"a", "one object"}, {"b", "another one"}}));
  ItemSource download(Direction::kDownload, items);
  engine.Run(download);
  EXPECT_EQ(upload.finished() + download.finished(), 4U);
  // The engine never needed a buffer of its own.
  EXPECT_EQ(upload.engine_buffers() + download.engine_buffers(), 0U);
}

TEST(TasksWithAndWithoutTheirOwnBufferShareARun) {
  FakeNic nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(2), &nic);
  ProgramBuffer buffer(kMib, &nic);
  const std::vector<Item> items = {{"a", "in a buffer of the program", &buffer},
                                   {"b", "in one of the engine"},
                                   {"c", "and in another one of it"}};
  ItemSource upload(Direction::kUpload, items);
  engine.Run(upload);
  ItemSource download(Direction::kDownload, items);
  engine.Run(download);
  EXPECT_EQ(upload.finished() + download.finished(), 6U);
  EXPECT_EQ(store.objects().size(), 3U);
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(TokenOf(request).address == AddressOf(buffer),
              request.key == "a");
  }
  // The engine's two were made when the first run needed them.
  EXPECT_EQ(nic.live_registrations(), 3U);
}

TEST(BufferHasOneTaskAtATime) {
  FakeNic nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(2), &nic);
  ProgramBuffer buffer(kMib, &nic);
  ItemSource both(Direction::kUpload,
                  {{"a", "some data", &buffer}, {"b", "some data", &buffer}});
  EXPECT_ERROR(engine.Run(both), "a buffer that another task still has");

  // After the run nobody has it, so it can be used again.
  ItemSource one(Direction::kUpload, {{"c", "some data", &buffer}});
  engine.Run(one);
  EXPECT_EQ(one.finished(), 1U);
  EXPECT_EQ(store.objects().at("c"), "some data");
}

TEST(TaskHasToFitIntoItsBufferAndIntoOneOfTheEngine) {
  FakeNic nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  EngineConfig engine_config = MakeConfig(1);
  engine_config.buffer_plan.request_size = 4 * kMib;
  Engine engine(&config, engine_config, &nic);
  ProgramBuffer small(kMib, &nic);
  ProgramBuffer large(8 * kMib, &nic);
  EXPECT_EQ(small.size(), kHugePageSize);

  ItemSource too_much(Direction::kDownload,
                      {{"a", std::string(3 * kMib, 'x'), &small}});
  EXPECT_ERROR(engine.Run(too_much),
               "GET of 3145728 bytes doesn't fit into the buffer of 2097152");
  // After a failed request, the buffer of the engine has to take over.
  ItemSource more_than_the_engine_has(
      Direction::kDownload, {{"a", std::string(5 * kMib, 'x'), &large}});
  EXPECT_ERROR(engine.Run(more_than_the_engine_has),
               "GET of 5242880 bytes doesn't fit into the buffer of 4194304");
  EXPECT_EQ(store.log().size(), 0U);
}

// The tasks of two threads take the buffers from the same pool.
TEST(BuffersGoFromTaskToTaskAcrossThreads) {
  constexpr size_t kObjects = 200;
  FakeNic nic;
  const FakeStore store(&nic);
  const S3Config config = store.Config();
  EngineConfig engine_config = MakeConfig(2);
  engine_config.buffer_plan.threads = 2;
  Engine engine(&config, engine_config, &nic);
  std::vector<std::unique_ptr<ProgramBuffer>> buffers;
  std::vector<ProgramBuffer*> pool;
  for (size_t i = 0; i < engine.slots(); ++i) {
    buffers.push_back(std::make_unique<ProgramBuffer>(kMib, &nic));
    pool.push_back(buffers.back().get());
  }
  PoolSource upload(Direction::kUpload, kObjects, pool);
  engine.Run(upload);
  PoolSource download(Direction::kDownload, kObjects, pool);
  engine.Run(download);
  EXPECT_EQ(upload.finished() + download.finished(), 2 * kObjects);
  const Objects objects = store.objects();
  EXPECT_EQ(objects.size(), kObjects);
  for (size_t i = 0; i < kObjects; ++i) {
    EXPECT(objects.at(std::to_string(i)) == PoolSource::DataOf(i));
  }
  // No request failed, so they are all as they were, and the only ones.
  for (const auto& buffer : buffers) {
    EXPECT(buffer->AllowsRdma());
  }
  EXPECT_EQ(nic.live_registrations(), engine.slots());
}

// A source may give a buffer to its next task as soon as it hears that the
// last one has ended, also from another thread. Here another engine takes it
// right in that call.
TEST(BufferIsFreeWhenTheSourceHearsOfTheEnd) {
  FakeNic nic;
  FakeStore store(&nic);
  store.Put("there", "some data");
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(1), &nic);
  Engine other_engine(&config, MakeConfig(1), &nic);
  ProgramBuffer buffer(kMib, &nic);
  size_t nested_runs = 0;
  // Fails with 404, which no attempt can change.
  ItemSource source(Direction::kDownload, {{"there", "some data", &buffer},
                                           {"missing", "?", &buffer}});
  source.set_on_end([&] {
    // After the first task the buffer is as before. The server of the second
    // one has seen a token and failed.
    EXPECT_EQ(buffer.AllowsRdma(), nested_runs == 0);
    ItemSource nested(Direction::kDownload, {{"there", "some data", &buffer}});
    other_engine.Run(nested);
    EXPECT_EQ(nested.finished(), 1U);
    ++nested_runs;
  });
  engine.Run(source);
  EXPECT_EQ(source.finished(), 1U);
  EXPECT_EQ(source.tolerated(), 1U);
  EXPECT_EQ(nested_runs, 2U);
}

// When a run ends early, the servers of its requests can still be at work.
TEST(EndOfARunEndsTheAccessOfServersThatMayStillAct) {
  FakeNic nic;
  FakeStore store(&nic);
  store.set_faults([](const StoreRequest& request) {
    Fault fault;
    if (request.key == "refused") {
      fault.apply = false;
      fault.reply = EmptyReply(400);
    } else {
      fault.delay = std::chrono::milliseconds(300);
    }
    return fault;
  });
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(2), &nic);
  auto refused = std::make_unique<ProgramBuffer>(kMib, &nic);
  auto slow = std::make_unique<ProgramBuffer>(kMib, &nic);
  auto unused = std::make_unique<ProgramBuffer>(kMib, &nic);
  ItemSource source(Direction::kUpload, {{"refused", "data", refused.get()},
                                         {"slow", "data", slow.get()}});
  source.set_ends_run_on_failure(true);
  EXPECT_ERROR(engine.Run(source), "HTTP 400");
  EXPECT(!refused->AllowsRdma() && !slow->AllowsRdma());
  EXPECT_EQ(nic.live_registrations(), 1U);

  // The addresses of such a buffer never come back, those of others do.
  for (auto* const buffer : {&refused, &slow, &unused}) {
    char* const address = (*buffer)->data();
    const size_t size = (*buffer)->size();
    buffer->reset();
    EXPECT_EQ(AreTaken(address, size), buffer != &unused);
  }
  EXPECT_EQ(nic.live_registrations(), 0U);
}

// The server answers every upload with this status, and the NIC refuses to end
// the registration of the buffer afterwards. After 503 the engine would repeat
// the request, after 400 it wouldn't.
void ExpectThatBufferStaysForGood(int status) {
  FakeNic nic;
  FakeStore store(&nic);
  store.set_faults([status](const StoreRequest& /*request*/) {
    Fault fault;
    fault.apply = false;
    fault.reply = EmptyReply(status);
    return fault;
  });
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(1), &nic);
  auto buffer = std::make_unique<ProgramBuffer>(kMib, &nic);
  ItemSource source(Direction::kUpload, {{"object", "data", buffer.get()}});
  nic.set_revocations_until_failure(0);
  const std::string error = testing::ErrorOf([&] { engine.Run(source); });
  // Why it was needed, and why it didn't work.
  EXPECT_CONTAINS(error, "HTTP " + std::to_string(status));
  EXPECT_CONTAINS(error, "injected revocation failure");
  EXPECT(!buffer->AllowsRdma());
  EXPECT_EQ(source.tolerated(), 0U);
  // For another attempt, the engine has made a buffer of its own before.
  const size_t registrations = status == 503 ? 2 : 1;
  EXPECT_EQ(nic.live_registrations(), registrations);

  // The server may still read the memory, so it has to stay where it is.
  char* const address = buffer->data();
  const size_t size = buffer->size();
  nic.set_revocations_until_failure(0);
  buffer.reset();
  EXPECT_EQ(nic.live_registrations(), registrations);
  EXPECT(AreTaken(address, size));
  EXPECT_EQ(std::string(address, 4), "data");
}

TEST(BufferThatCannotBeRevokedStaysForGood) {
  ExpectThatBufferStaysForGood(503);
  ExpectThatBufferStaysForGood(400);
}

}  // namespace
}  // namespace verb_s3
