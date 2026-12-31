// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What a session sets up, and an engine that works with it, with a fake store
// and two fake NICs. Nothing here says how real NICs behave.
#include "session.h"

#include <sched.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "endpoint.h"
#include "engine.h"
#include "memory_limits.h"
#include "nic.h"
#include "plan.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_config.h"
#include "s3_message.h"
#include "source.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/fake_system.h"
#include "support/testing.h"
#include "util.h"

namespace verb_s3 {
namespace {

// What the replacements below give to the library.
FakeNic* fake_nic = nullptr;
MemoryLimits memory_limits;

// A session wants an object of its own.
class SharedNic : public Rdma {
 public:
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                             uint64_t size) override {
    return fake_nic->RegisterBuffer(data, size);
  }
  int Mtu(size_t nic_index) const override { return fake_nic->Mtu(nic_index); }
  std::string Describe() const override { return fake_nic->Describe(); }
};

}  // namespace

// These replace the functions of the library, see CMakeLists.txt.
std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& /*nics*/,
                               const RdmaSettings& /*settings*/) {
  return std::make_unique<SharedNic>();
}
void RequireRdmaLibraries() {}
MemoryLimits CurrentMemoryLimits() { return memory_limits; }

namespace {

constexpr size_t kObjectSize = 5000;

// A machine with two NICs, and a store that both reach.
class Fixture {
 public:
  Fixture() : store_(&nic_) {
    fake_nic = &nic_;
    memory_limits = {.available = 8192 * kMib, .lockable = UINT64_MAX};
    system_.AddGid("mlx5_0", 1, 3, "127.0.0.1", "ens0");
    system_.AddGid("mlx5_1", 1, 3, "127.0.0.2", "ens1");
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  FakeNic& nic() { return nic_; }
  const FakeStore& store() const { return store_; }
  void SetNumaNode(const std::string& nic, const std::string& node) {
    system_.Set("class/infiniband/" + nic + "/device/numa_node", node);
  }
  // `cpus` is a list such as "0-3,8".
  void SetCpusOfNode(const std::string& node, const std::string& cpus) {
    system_.Set("devices/system/node/node" + node + "/cpulist", cpus);
  }

  // Returns the settings for a session with this store and these NICs.
  SessionSettings MakeSettings() const {
    SessionSettings settings;
    settings.s3 = store_.Config();
    settings.threads = 2;
    settings.concurrency = 2;
    settings.sysfs = system_.root();
    return settings;
  }

 private:
  FakeNic nic_;
  FakeStore store_;
  FakeSystem system_;
};

// Uploads so many objects, one request for each, and downloads them again if
// it is told to.
class ObjectSource : public Source {
 public:
  ObjectSource(Direction direction, size_t count)
      : direction_(direction), count_(count) {}

  // Returns the contents of the object with this number. No two are the same.
  static std::string DataOf(size_t index) {
    std::string data(kObjectSize, '\0');
    for (size_t i = 0; i < data.size(); ++i) {
      data[i] = static_cast<char>('a' + (index + i / 7) % 26);
    }
    return data;
  }

  bool Next(Task& task, char* buffer) override {
    const size_t index = next_++;
    if (index >= count_) {
      return false;
    }
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(index);
    task.direction = direction_;
    task.size = kObjectSize;
    task.item = index;
    if (direction_ == Direction::kUpload) {
      const std::string data = DataOf(index);
      std::copy(data.begin(), data.end(), buffer);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    if (direction_ == Direction::kDownload) {
      EXPECT(std::string(buffer, task.size) == DataOf(task.item));
    }
    ++finished_;
    return FinishAction::kComplete;
  }

  size_t finished() const { return finished_; }

 private:
  const Direction direction_;
  const size_t count_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> finished_{0};
};

// Checks that every request for data named a buffer of the NIC that its
// connection used, and had no data in its body. Returns how many requests went
// through the NIC with each address.
std::map<std::string, size_t> ExpectOnlyRdma(const FakeStore& store) {
  std::map<std::string, size_t> requests;
  for (const StoreRequest& request : store.log()) {
    const bool moves_data = !request.key.empty();
    EXPECT_EQ(request.headers.contains("x-amz-rdma-token"), moves_data);
    if (!moves_data) {
      continue;
    }
    const std::optional<TokenInfo> token =
        ParseToken(request.Header("x-amz-rdma-token"));
    EXPECT(token.has_value() && token->gid == GidOf(request.client));
    if (request.method == "PUT") {
      EXPECT_EQ(request.Header("content-length"), "0");
    }
    ++requests[request.client];
  }
  return requests;
}

// Returns the CPUs that the calling thread may use.
cpu_set_t AllowedCpus() {
  cpu_set_t allowed;
  EXPECT_EQ(sched_getaffinity(/*pid=*/0, sizeof(allowed), &allowed), 0);
  return allowed;
}

// Without other orders, the route to the store says which NIC it is.
TEST(RouteChoosesTheNic) {
  const Fixture fixture;
  const Session session(fixture.MakeSettings());
  EXPECT_EQ(session.nics().size(), 1U);
  for (const Nic& nic : session.nics()) {
    EXPECT_EQ(nic.ibdev, "mlx5_0");
  }
  EXPECT_EQ(session.s3().paths.size(), 1U);
  for (const Path& path : session.s3().paths) {
    EXPECT_EQ(path.rdma_nic, 0U);
    EXPECT_EQ(path.local_address, "127.0.0.1");
  }
  EXPECT(session.rdma() != nullptr);
  EXPECT_CONTAINS(session.About(), "NIC: mlx5_0 port 1 (ens0, 127.0.0.1)");
}

// The engine works with what the session set up: every payload goes through
// the NIC of its connection, and with two NICs through both.
TEST(EngineOfASessionMovesAllDataByRdma) {
  constexpr size_t kObjects = 8;
  for (const char* nics : {"", "mlx5_0,mlx5_1"}) {
    Fixture fixture;
    SessionSettings settings = fixture.MakeSettings();
    settings.nics = nics;
    const Session session(settings);
    const size_t nic_count = *nics == '\0' ? 1 : 2;
    EXPECT_EQ(session.nics().size(), nic_count);
    EXPECT_EQ(session.s3().paths.size(), nic_count);
    {
      EngineConfig config;
      config.buffer_plan = session.Plan(kObjectSize);
      EXPECT_EQ(config.buffer_plan.threads, 2);
      EXPECT_EQ(config.buffer_plan.concurrency, 2);
      Engine engine(&session.s3(), config, session.rdma());
      ObjectSource upload(Direction::kUpload, kObjects);
      engine.Run(upload);
      EXPECT_EQ(upload.finished(), kObjects);
      ObjectSource download(Direction::kDownload, kObjects);
      engine.Run(download);
      EXPECT_EQ(download.finished(), kObjects);
    }
    EXPECT_EQ(fixture.store().objects().size(), kObjects);
    for (const auto& [key, data] : fixture.store().objects()) {
      EXPECT(data == ObjectSource::DataOf(std::stoul(key)));
    }

    const std::map<std::string, size_t> requests =
        ExpectOnlyRdma(fixture.store());
    size_t count = 0;
    for (const auto& [address, requests_of_nic] : requests) {
      count += requests_of_nic;
    }
    EXPECT_EQ(count, 2 * kObjects);
    EXPECT_EQ(requests.size(), nic_count);
    EXPECT_EQ(fixture.nic().live_registrations(), 0U);
  }
}

// TCP needs neither the RDMA libraries nor a NIC that knows RDMA.
TEST(SessionForTcpNeedsNoRdma) {
  const Fixture fixture;
  SessionSettings settings = fixture.MakeSettings();
  settings.uses_rdma = false;
  {
    const Session session(settings);
    EXPECT(session.rdma() == nullptr);
    EXPECT_EQ(session.nics().size(), 1U);  // For whoever asks where it went.
  }

  const FakeSystem without_nics;
  settings.sysfs = without_nics.root();
  {
    const Session session(settings);
    EXPECT(session.rdma() == nullptr);
    EXPECT(session.nics().empty());
    EXPECT_EQ(session.About(), "");
  }
  // Somebody who names NICs wants them, also for TCP.
  settings.nics = "mlx5_0";
  EXPECT_ERROR(Session{settings}, "mlx5_0");
  settings.nics = "";
  settings.uses_rdma = true;
  EXPECT_ERROR(Session{settings}, "NIC");
}

// A program with other work has chosen the CPUs of its threads itself. So a
// session moves its thread only if it was asked to.
TEST(SessionMovesItsThreadOnlyIfAsked) {
  Fixture fixture;
  const cpu_set_t before = AllowedCpus();
  size_t cpu = 0;
  while (!CPU_ISSET(cpu, &before)) {
    ++cpu;
  }
  cpu_set_t of_node;
  CPU_ZERO(&of_node);
  CPU_SET(cpu, &of_node);
  for (const char* nic : {"mlx5_0", "mlx5_1"}) {
    fixture.SetNumaNode(nic, "0");
  }
  fixture.SetCpusOfNode("0", std::to_string(cpu));

  SessionSettings settings = fixture.MakeSettings();
  EXPECT(!settings.stays_close_to_nics);
  {
    const Session session(settings);
  }
  cpu_set_t used = AllowedCpus();
  EXPECT(CPU_EQUAL(&used, &before));

  settings.stays_close_to_nics = true;
  {
    const Session session(settings);
  }
  used = AllowedCpus();
  EXPECT(CPU_EQUAL(&used, &of_node));
}

// Somebody can have chosen the CPUs, for example with taskset.
TEST(OnlyAllowedCpusAreUsed) {
  Fixture fixture;
  for (const char* nic : {"mlx5_0", "mlx5_1"}) {
    fixture.SetNumaNode(nic, "0");
  }
  fixture.SetCpusOfNode("0", "0-" + std::to_string(CPU_SETSIZE - 1));
  cpu_set_t allowed = AllowedCpus();
  size_t cpu = 0;
  while (!CPU_ISSET(cpu, &allowed)) {
    ++cpu;
  }
  CPU_ZERO(&allowed);
  CPU_SET(cpu, &allowed);
  EXPECT_EQ(sched_setaffinity(/*pid=*/0, sizeof(allowed), &allowed), 0);

  SessionSettings settings = fixture.MakeSettings();
  settings.stays_close_to_nics = true;
  const Session session(settings);
  const cpu_set_t used = AllowedCpus();
  EXPECT(CPU_EQUAL(&used, &allowed));
}

}  // namespace
}  // namespace verb_s3
