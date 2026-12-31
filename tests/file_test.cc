// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Files and directories as the library and the sources of its work reach them.
#include "file.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <vector>

#include "support/temporary_directory.h"
#include "support/testing.h"

namespace verb_s3 {
namespace {

TEST(PathsAreJoinedWithOneSlash) {
  EXPECT_EQ(JoinPath("a", "b"), "a/b");
  EXPECT_EQ(JoinPath("a/", "b"), "a/b");
  EXPECT_EQ(JoinPath("/", "b"), "/b");
  EXPECT_EQ(JoinPath("a", "b/c"), "a/b/c");

  EXPECT_EQ(BaseName("a/b/c"), "c");
  EXPECT_EQ(BaseName("/c"), "c");
  EXPECT_EQ(BaseName("c"), "c");
  EXPECT_EQ(BaseName("a/"), "");
}

TEST(PathsHaveTheTypeOfWhatTheirSymlinksLeadTo) {
  const TemporaryDirectory directory;
  directory.Write("file", "data");
  directory.Create("below");
  directory.Link("to file", "file");
  directory.Link("to nothing", "missing");
  directory.MakePipe("pipe");
  const struct {
    const char* name;
    PathType type;
  } cases[] = {{"file", PathType::kRegularFile},
               {"below", PathType::kDirectory},
               {"to file", PathType::kRegularFile},
               {"to nothing", PathType::kMissing},
               {"missing", PathType::kMissing},
               // A file has nothing below it.
               {"file/below", PathType::kMissing},
               {"pipe", PathType::kOther}};
  for (const auto& test_case : cases) {
    EXPECT(TypeOf(directory.PathOf(test_case.name)) == test_case.type);
  }
}

TEST(NamesInADirectoryComeSorted) {
  const TemporaryDirectory directory;
  directory.Write("b", "");
  directory.Write("a", "");
  directory.Write(".hidden", "");
  directory.Create("c/below");
  const std::vector<std::string> expected = {".hidden", "a", "b", "c"};
  EXPECT(NamesIn(directory.path()) == expected);

  // Only a directory has names in it.
  EXPECT(NamesIn(directory.PathOf("missing")).empty());
  EXPECT(NamesIn(directory.PathOf("a")).empty());
}

TEST(DescriptorIsClosedByItsOwner) {
  const TemporaryDirectory directory;
  directory.Write("below/file", "data");
  int raw = -1;
  {
    const FileDescriptor below =
        OpenAt(AT_FDCWD, directory.PathOf("below"), O_RDONLY | O_DIRECTORY);
    EXPECT(below.is_open());
    // Names are relative to the directory that is given.
    FileDescriptor file = OpenAt(below.get(), "file", O_RDONLY);
    EXPECT(file.is_open());
    raw = file.get();
    char data[4];
    EXPECT_EQ(read(raw, data, sizeof(data)), 4);
    // It closes when it starts another program.
    EXPECT_EQ(fcntl(raw, F_GETFD), FD_CLOEXEC);

    const FileDescriptor other(file.Release());
    EXPECT(!file.is_open());
    EXPECT_EQ(other.get(), raw);
    EXPECT_EQ(fcntl(raw, F_GETFD), FD_CLOEXEC);  // It is still open.
  }
  EXPECT_EQ(fcntl(raw, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);

  const FileDescriptor missing =
      OpenAt(AT_FDCWD, directory.PathOf("missing"), O_RDONLY);
  EXPECT(!missing.is_open());
  EXPECT_EQ(errno, ENOENT);
}

// Not every filesystem can do it, and then the file is used as it is.
TEST(DirectIoIsChosenWhereItWorks) {
  const TemporaryDirectory directory;
  const std::string path = directory.Write("file", "data");
  const FileDescriptor file = OpenAt(AT_FDCWD, path, O_RDONLY);
  EXPECT(file.is_open());
  UseDirectIo(file, path);
  char data[4];
  if ((fcntl(file.get(), F_GETFL) & O_DIRECT) == 0) {
    EXPECT_EQ(read(file.get(), data, sizeof(data)), 4);
  }

  const FileDescriptor none;
  EXPECT_ERROR(UseDirectIo(none, "the name"),
               "cannot choose direct I/O for the name");
}

}  // namespace
}  // namespace verb_s3
