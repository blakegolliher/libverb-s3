// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The smallest program that needs the library and also what the library is
// linked to. It opens a connection, which sends nothing yet.
#include <cstdio>
#include <exception>

#include "s3_config.h"
#include "s3_connection.h"

int main() {
  try {
    verb_s3::S3Config config;
    config.paths.resize(1);
    const verb_s3::S3Connection connection(&config, /*index=*/0);
    return connection.handle() != nullptr ? 0 : 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
