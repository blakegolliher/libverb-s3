// SPDX-License-Identifier: BSD-3-Clause
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the library asks a server about objects, with a fake store: listings of
// any length, what is there, deletions, and the names of buckets and objects.
#include "s3_operations.h"

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "control_request.h"
#include "listing.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_url.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "xml.h"

namespace verb_s3 {
namespace {

// What an object of a listing says besides its name.
constexpr char kDetails[] =
    "<LastModified>2026-01-01T00:00:00.000Z</LastModified><Size>3</Size>";

// Returns a page of a listing with these names, as S3 encodes them. With a
// token, more pages follow.
std::string MakePage(const std::vector<std::string>& encoded_keys,
                     const std::string& next_token = "") {
  std::string page =
      "<ListBucketResult><Name>bucket</Name><EncodingType>url</EncodingType>";
  for (const std::string& key : encoded_keys) {
    page += "<Contents><Key>" + key + "</Key>" + kDetails + "</Contents>";
  }
  page += next_token.empty()
              ? "<IsTruncated>false</IsTruncated>"
              : "<IsTruncated>true</IsTruncated><NextContinuationToken>" +
                    next_token + "</NextContinuationToken>";
  return page + "</ListBucketResult>";
}

// Makes the store answer every request for a listing with the page that
// belongs to its token. The first request has the token "".
void ServePages(FakeStore& store, std::map<std::string, std::string> pages) {
  store.set_faults([pages = std::move(pages)](const StoreRequest& request) {
    Fault fault;
    if (!request.Has("list-type")) {
      return fault;
    }
    const auto found = pages.find(request.Has("continuation-token")
                                      ? request.query.at("continuation-token")
                                      : "");
    StoreReply reply;
    if (found == pages.end()) {
      reply.status = 400;
    } else {
      reply.body = found->second;
    }
    fault.reply = reply;
    return fault;
  });
}

// Returns the names that ListObjects() finds below `prefix`.
std::vector<std::string> KeysBelow(S3Connection& connection,
                                   const std::string& prefix) {
  std::vector<std::string> keys;
  ListObjects(
      connection, "bucket", prefix,
      [&keys](const ListedObject& object) { keys.push_back(object.key); });
  return keys;
}

// Stores an object.
void Put(S3Connection& connection, const std::string& key,
         const std::string& data) {
  S3Request request = MakeRequest("PUT", "bucket", key);
  request.payload = HttpUpload{data.data(), data.size()};
  EXPECT(connection.Run(request).HasSuccessStatus());
}

TEST(ListingsNameWhatIsBelowThePrefix) {
  const FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  Put(connection, "below/first", "1");
  Put(connection, "below/a name with spaces", "22");
  Put(connection, "beside", "333");

  std::map<std::string, size_t> sizes;
  ListObjects(connection, "bucket", "below/",
              [&sizes](const ListedObject& object) {
                sizes[object.key] = object.size;
                EXPECT_EQ(object.modified, 1'767'225'600);  // 2026-01-01
              });
  const std::map<std::string, size_t> expected = {
      {"below/first", 1}, {"below/a name with spaces", 2}};
  EXPECT(sizes == expected);
  EXPECT(KeysBelow(connection, "nothing/").empty());
}

// A server sends at most 1,000 names at a time.
TEST(ListingsFollowTheirPages) {
  FakeStore store;
  ServePages(store, {{"", MakePage({"a", "b"}, "second")},
                     {"second", MakePage({}, "third")},
                     {"third", MakePage({"c"})}});
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  const std::vector<std::string> expected = {"a", "b", "c"};
  EXPECT(KeysBelow(connection, "some/prefix") == expected);

  std::vector<std::string> tokens;
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(request.method, "GET");
    EXPECT_EQ(request.key, "");
    EXPECT_EQ(request.query.at("list-type"), "2");
    EXPECT_EQ(request.query.at("prefix"), "some/prefix");
    EXPECT_EQ(request.query.at("encoding-type"), "url");
    tokens.push_back(request.Has("continuation-token")
                         ? request.query.at("continuation-token")
                         : "");
  }
  const std::vector<std::string> expected_tokens = {"", "second", "third"};
  EXPECT(tokens == expected_tokens);
}

// A name can have any byte, which XML can't carry. So the server encodes it.
TEST(ListedNamesAreDecoded) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  ServePages(store, {{"", MakePage({"a%20b%2Fc+d%0A", "100%25"})}});
  const std::vector<std::string> expected = {"a b/c d\n", "100%"};
  EXPECT(KeysBelow(connection, "") == expected);

  for (const char* broken : {"a%2", "a%zz", "%"}) {
    ServePages(store, {{"", MakePage({broken})}});
    EXPECT_ERROR(KeysBelow(connection, ""),
                 std::string("cannot list s3://bucket/: the name '") + broken +
                     "' is not encoded correctly");
  }
}

TEST(ListingsThatCannotBeRightAreRefused) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  const struct {
    std::map<std::string, std::string> pages;
    const char* problem;
  } cases[] = {
      {{{"", MakePage({"a"}, "again")}, {"again", MakePage({"b"}, "again")}},
       "the server wants to send the same page again"},
      {{{"",
         "<ListBucketResult><Name>other</Name>"
         "<IsTruncated>false</IsTruncated></ListBucketResult>"}},
       "the server listed the bucket 'other' instead"},
      {{{"", "<ListBucketResult></ListBucketResult>"}},
       "the server doesn't say whether there are more objects"},
      {{{"",
         "<ListBucketResult><IsTruncated>true</IsTruncated>"
         "</ListBucketResult>"}},
       "there are more objects, but the server doesn't say how to get them"},
      {{{"", "<Other/>"}}, "ListBucketResult"},
      {{}, "HTTP 400"},
  };
  for (const auto& test_case : cases) {
    ServePages(store, test_case.pages);
    EXPECT_ERROR(KeysBelow(connection, "x/"),
                 std::string("cannot list s3://bucket/x/: "));
    EXPECT_ERROR(KeysBelow(connection, "x/"), test_case.problem);
  }
}

// What is wrong with an object of a listing. Another size or date than the
// real one could make somebody skip a file that has changed.
TEST(ListedObjectsNeedNameSizeAndDate) {
  const struct {
    const char* contents;
    const char* problem;
  } cases[] = {
      {"<Size>1</Size><LastModified>2026-01-01T00:00:00Z</LastModified>",
       "there is an object without a name"},
      {"<Key>a</Key><LastModified>2026-01-01T00:00:00Z</LastModified>",
       "the size of a is ''"},
      {"<Key>a</Key><Size>-1</Size>"
       "<LastModified>2026-01-01T00:00:00Z</LastModified>",
       "the size of a is '-1'"},
      {"<Key>a</Key><Size>1</Size>", "the date of a is ''"},
      {"<Key>a</Key><Size>1</Size>"
       "<LastModified>2026-02-31T00:00:00Z</LastModified>",
       "the date of a is '2026-02-31T00:00:00Z'"},
      {"<Key>a</Key><Size>1</Size>"
       "<LastModified>2026-01-01T00:00:00</LastModified>",
       "the date of a is '2026-01-01T00:00:00'"},
      {"<Key>a</Key><Size>1</Size>"
       "<LastModified>2026-01-01T24:00:00Z</LastModified>",
       "the date of a is '2026-01-01T24:00:00Z'"},
      {"<Key>a</Key><Size>1</Size>"
       "<LastModified>2026-01-01T00:00:00.5xZ</LastModified>",
       "the date of a is '2026-01-01T00:00:00.5xZ'"},
  };
  for (const auto& test_case : cases) {
    const std::string page =
        std::string(
            "<ListBucketResult><IsTruncated>false</IsTruncated>"
            "<Contents>") +
        test_case.contents + "</Contents></ListBucketResult>";
    EXPECT_ERROR(ParseListingPage(ParseXml(page).value()), test_case.problem);
  }
}

TEST(HeadSaysWhatIsThere) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  EXPECT(!HeadObject(connection, "bucket", "object").has_value());

  Put(connection, "object", "some data");
  const std::optional<ObjectInfo> info =
      HeadObject(connection, "bucket", "object");
  EXPECT(info.has_value());
  EXPECT_EQ(info.value_or(ObjectInfo{}).size, 9U);
  EXPECT_EQ(info.value_or(ObjectInfo{}).etag, FakeEtag("some data"));

  store.set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.reply = EmptyReply(403);
    return fault;
  });
  EXPECT_ERROR(HeadObject(connection, "bucket", "object"),
               "HEAD s3://bucket/object: HTTP 403");
}

TEST(DeletionsSayWhatIsLeft) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  Put(connection, "object", "some data");
  EXPECT_EQ(DeleteObject(connection, "bucket", "object"), "");
  EXPECT(store.objects().empty());
  // It is gone already.
  EXPECT_EQ(DeleteObject(connection, "bucket", "object"), "");

  // Here, the server only hides the object.
  store.set_versioning("Enabled");
  Put(connection, "object", "some data");
  EXPECT_CONTAINS(DeleteObject(connection, "bucket", "object"),
                  "the bucket keeps old versions of its objects");
  EXPECT_EQ(DeleteObject(connection, "bucket", "object", "some-version"), "");
  EXPECT_EQ(store.log().back().query.at("versionId"), "some-version");

  store.set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.apply = false;
    fault.reply = EmptyReply(403);
    return fault;
  });
  EXPECT_CONTAINS(DeleteObject(connection, "bucket", "object"), "HTTP 403");
}

TEST(UrlsNameBucketAndKey) {
  const struct {
    const char* url;
    const char* bucket;
    const char* key;
    const char* prefix;
  } cases[] = {{"s3://bucket", "bucket", "", ""},
               {"s3://bucket/", "bucket", "", ""},
               {"s3://bucket/key", "bucket", "key", "key/"},
               {"s3://bucket/a/b/", "bucket", "a/b/", "a/b/"},
               {"s3://bucket//a b", "bucket", "/a b", "/a b/"}};
  for (const auto& test_case : cases) {
    EXPECT(IsS3Url(test_case.url));
    const S3Url url = ParseS3Url(test_case.url);
    EXPECT_EQ(url.bucket, test_case.bucket);
    EXPECT_EQ(url.key, test_case.key);
    const S3Url prefix = ParseS3Prefix(test_case.url);
    EXPECT_EQ(prefix.bucket, test_case.bucket);
    EXPECT_EQ(prefix.key, test_case.prefix);
  }
  EXPECT_EQ(FormatS3Url("bucket", "a/b"), "s3://bucket/a/b");
  EXPECT_EQ(FormatS3Url("bucket", ""), "s3://bucket/");

  for (const char* url : {"s3://", "s3:///key", "bucket/key", "/a/file", ""}) {
    EXPECT_ERROR(ParseS3Url(url),
                 std::string("not an S3 URL (s3://bucket/key): ") + url);
    EXPECT_ERROR(ParseS3Prefix(url), "not an S3 URL");
  }
  EXPECT(!IsS3Url("bucket/key"));
  EXPECT(!IsS3Url("/a/file"));
}

}  // namespace
}  // namespace verb_s3
