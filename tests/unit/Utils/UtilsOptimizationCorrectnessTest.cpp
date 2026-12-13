#include "Utils/ADT/PriorityWorkList.h"
#include "Utils/ADT/PushPopCache.h"
#include "Utils/ADT/TarjanScc.h"
#include "Utils/ADT/TwoLevelWorkList.h"
#include "Utils/ADT/UnionFind.h"
#include "Utils/Algorithms/Graph/IntervalReachability.h"
#include "Utils/FastCluster/FastCluster.h"
#include "Utils/Formats/SExpr.h"
#include "Utils/Formats/cJSON.h"
#include "Utils/Formats/json11.hpp"
#include "Utils/Formats/pcomb/pcomb.h"
#include "Utils/LLVM/Demangle.h"
#include "Utils/LLVM/FIFOWorkList.h"
#include "Utils/LLVM/PackedTypeLayout.h"
#include "Utils/LLVM/StringUtils.h"
#include "Utils/Parallel/ThreadSafe.h"
#include "Utils/Platform/Timer.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>

#include <gtest/gtest.h>

namespace {

TEST(UtilsOptimizationCorrectnessTest, TarjanSccDenseCliqueAndUnification) {
  // 2 dense cliques (0..19) and (20..39) connected by a bridge 0 -> 20,
  // plus aliased nodes 40..44 unified onto 0.
  const uint32_t N = 45;
  std::vector<std::vector<uint32_t>> adj(N);
  for (uint32_t i = 0; i < 20; ++i)
    for (uint32_t j = 0; j < 20; ++j)
      if (i != j)
        adj[i].push_back(j);
  for (uint32_t i = 20; i < 40; ++i)
    for (uint32_t j = 20; j < 40; ++j)
      if (i != j)
        adj[i].push_back(j);
  adj[0].push_back(20);
  // Add an edge pointing to a non-root unified node.
  adj[25].push_back(42);
  adj[25].pop_back(); // keep DAG order 0..19 -> 20..39

  auto root = [](uint32_t u) { return u >= 40 ? 0u : u; };
  auto succ = [&](uint32_t u) -> const std::vector<uint32_t> & {
    return adj[u];
  };

  std::vector<uint32_t> sccIndex;
  std::vector<uint32_t> revTopo;
  const uint32_t numSccs =
      FindStronglyConnectedComponents(N, root, succ, sccIndex, revTopo);

  EXPECT_EQ(numSccs, 2u);
  EXPECT_EQ(revTopo.size(), 40u);
  for (uint32_t i = 1; i < 20; ++i)
    EXPECT_EQ(sccIndex[i], sccIndex[0]);
  for (uint32_t i = 21; i < 40; ++i)
    EXPECT_EQ(sccIndex[i], sccIndex[20]);
  // Reverse topological order: sink SCC (20..39) has smaller SCC index than
  // source SCC (0..19).
  EXPECT_GT(sccIndex[0], sccIndex[20]);
  for (size_t i = 1; i < revTopo.size(); ++i)
    EXPECT_LE(sccIndex[revTopo[i - 1]], sccIndex[revTopo[i]]);
}

TEST(UtilsOptimizationCorrectnessTest, UnionFindAscendingAndDescendingChains) {
  const unsigned N = 20000;
  UnionFind asc(N);
  for (unsigned i = 0; i + 1 < N; ++i)
    asc.merge(i, i + 1);
  const unsigned rootAsc = asc.find(0);
  for (unsigned i = 0; i < N; ++i)
    EXPECT_EQ(asc.find(i), rootAsc);

  UnionFind desc(N);
  for (unsigned i = 0; i + 1 < N; ++i)
    desc.merge(i + 1, i);
  const unsigned rootDesc = desc.find(0);
  for (unsigned i = 0; i < N; ++i)
    EXPECT_EQ(desc.find(i), rootDesc);

  unsigned extra = desc.mk();
  EXPECT_FALSE(desc.connected(0, extra));
  desc.join(extra, N - 1);
  EXPECT_TRUE(desc.connected(0, extra));
}

TEST(UtilsOptimizationCorrectnessTest,
     FIFOWorkListPointerDedupNullAndBackwardShift) {
  std::vector<int> items(512);
  std::iota(items.begin(), items.end(), 0);
  util::FIFOWorkList<const int *> wl;

  // Include nullptr and 4-byte aligned pointers across multiple drain cycles.
  for (int round = 0; round < 5; ++round) {
    EXPECT_TRUE(wl.enqueue(nullptr));
    EXPECT_FALSE(wl.enqueue(nullptr));
    for (int i = 0; i < 512; ++i) {
      EXPECT_TRUE(wl.enqueue(&items[i]));
      EXPECT_FALSE(wl.enqueue(&items[i]));
    }
    auto preview = wl.peek(10);
    ASSERT_EQ(preview.size(), 10u);
    EXPECT_EQ(preview[0], nullptr);
    for (int i = 1; i < 10; ++i)
      EXPECT_EQ(preview[i], &items[i - 1]);

    EXPECT_EQ(wl.dequeue(), nullptr);
    for (int i = 0; i < 512; ++i)
      EXPECT_EQ(wl.dequeue(), &items[i]);
    EXPECT_TRUE(wl.empty());
  }
}

TEST(UtilsOptimizationCorrectnessTest,
     PriorityWorkListPeekMatchesDequeueDistinctAndTied) {
  struct Item {
    int priority;
    int id;
    bool operator==(const Item &o) const {
      return priority == o.priority && id == o.id;
    }
  };
  struct Cmp {
    bool operator()(const Item &a, const Item &b) const {
      return a.priority < b.priority;
    }
  };
  struct Hash {
    size_t operator()(const Item &x) const {
      return (static_cast<size_t>(x.priority) << 32) ^
             static_cast<size_t>(x.id);
    }
  };

  // Case 1: Strictly distinct priorities (exercises fast O(k log k) path).
  {
    std::vector<int> vals(200);
    std::iota(vals.begin(), vals.end(), 0);
    util::PriorityWorkList<const int *> wl;
    for (int i = 0; i < 200; ++i)
      EXPECT_TRUE(wl.enqueue(&vals[(i * 73) % 200]));
    auto preview = wl.peek(32);
    ASSERT_EQ(preview.size(), 32u);
    for (size_t i = 0; i < 32; ++i)
      EXPECT_EQ(wl.dequeue(), preview[i]);
  }

  // Case 2: Heavy priority ties on small heap (copy fallback).
  {
    util::PriorityWorkList<Item, Cmp, Hash> wl;
    for (int i = 0; i < 300; ++i)
      wl.enqueue(Item{i % 7, i});
    auto preview = wl.peek(40);
    ASSERT_EQ(preview.size(), 40u);
    for (size_t i = 0; i < 40; ++i)
      EXPECT_EQ(wl.dequeue(), preview[i]);
  }

  // Case 3: Heavy priority ties on large heap > 4096 (sparse overlay fallback).
  {
    util::PriorityWorkList<Item, Cmp, Hash> wl;
    for (int i = 0; i < 5000; ++i)
      wl.enqueue(Item{i % 13, i});
    auto preview = wl.peek(32);
    ASSERT_EQ(preview.size(), 32u);
    for (size_t i = 0; i < 32; ++i)
      EXPECT_EQ(wl.dequeue(), preview[i]);
  }
}

TEST(UtilsOptimizationCorrectnessTest, TwoLevelWorkListCopyAndPeek) {
  std::vector<int> vals(100);
  std::iota(vals.begin(), vals.end(), 0);
  util::TwoLevelWorkList<util::FIFOWorkList<int>,
                         util::PriorityWorkList<const int *>>
      wl;
  for (int g = 0; g < 4; ++g)
    for (int i = 0; i < 25; ++i)
      wl.enqueue({g, &vals[g * 25 + i]});

  auto copy = wl;
  auto preview = wl.peek(40);
  ASSERT_EQ(preview.size(), 40u);
  for (size_t i = 0; i < 40; ++i) {
    EXPECT_EQ(wl.dequeue(), preview[i]);
    EXPECT_EQ(copy.dequeue(), preview[i]);
  }
}

TEST(UtilsOptimizationCorrectnessTest, PushPopCacheMultiLevelPopAndClear) {
  PushPopCache<int> cache;
  cache.push();
  cache.add(1);
  cache.add(2);
  cache.add(1); // duplicate ignored
  EXPECT_EQ(cache.size(), 2u);
  EXPECT_TRUE(cache.contains(1));
  EXPECT_TRUE(cache.contains(2));

  cache.push();
  std::vector<int> batch = {2, 3, 4};
  cache.addAll(batch);
  EXPECT_EQ(cache.size(), 4u);
  EXPECT_TRUE(cache.contains(4));

  cache.pop(0);
  EXPECT_EQ(cache.size(), 4u);

  cache.pop(1);
  EXPECT_EQ(cache.size(), 2u);
  EXPECT_FALSE(cache.contains(3));
  EXPECT_FALSE(cache.contains(4));
  EXPECT_TRUE(cache.contains(2));

  cache.push();
  cache.add(5);
  cache.pop(2); // Pop all the way to size 0 (triggers clear fast path)
  EXPECT_TRUE(cache.empty());
  EXPECT_FALSE(cache.contains(1));
  EXPECT_FALSE(cache.contains(5));
}

TEST(UtilsOptimizationCorrectnessTest, FastClusterCutreeKLinearAndBalanced) {
  const int N = 200;
  std::vector<int> merge(2 * (N - 1));
  for (int i = 0; i < N - 1; ++i) {
    merge[i] = (i == 0) ? -1 : i;
    merge[(N - 1) + i] = -(i + 2);
  }
  for (int k : {1, 2, 10, 50, N}) {
    std::vector<int> labels(N, -1);
    cutree_k(N, merge.data(), k, labels.data());
    std::set<int> uniq(labels.begin(), labels.end());
    EXPECT_EQ(static_cast<int>(uniq.size()), k);
    EXPECT_EQ(*uniq.begin(), 0);
    EXPECT_EQ(*uniq.rbegin(), k - 1);
  }
}

TEST(UtilsOptimizationCorrectnessTest,
     IntervalReachabilityReversedBinaryTreeCompressesIntervals) {
  const uint32_t N = 511;
  lotus::graph::Adjacency revTree(N);
  for (uint32_t i = 1; i < N; ++i)
    revTree[i].push_back((i - 1) / 2);

  lotus::graph::IntervalReachabilityIndex idx(revTree);
  // Every node in a reversed tree only reaches its ancestors on the path to
  // root; spanning-forest postorder keeps intervals compact.
  EXPECT_TRUE(idx.reaches(510, 0));
  EXPECT_TRUE(idx.reaches(510, 254));
  EXPECT_FALSE(idx.reaches(0, 1));
  EXPECT_FALSE(idx.reaches(2, 1));
  EXPECT_LE(idx.numIntervals(), N * 12u);
}

TEST(UtilsOptimizationCorrectnessTest, DemangleUtilsPlainCppAndRust) {
  EXPECT_FALSE(DemangleUtils::isMangled("plain_c_func"));
  EXPECT_EQ(DemangleUtils::demangle("plain_c_func"), "plain_c_func");
  EXPECT_EQ(DemangleUtils::demangleWithCleanup(llvm::StringRef("plain_c_func")),
            "plain_c_func");

  const std::string cppSym = "_ZN3foo3barEi";
  EXPECT_TRUE(DemangleUtils::isMangled(cppSym));
  const std::string demCpp = DemangleUtils::demangle(cppSym);
  EXPECT_NE(demCpp.find("foo::bar"), std::string::npos);
  // Repeated query hits thread_local cache and returns identical result.
  EXPECT_EQ(DemangleUtils::demangle(cppSym), demCpp);

  const std::string rustSym =
      "_ZN4core3ptr13drop_in_place17h0123456789abcdefE";
  EXPECT_TRUE(DemangleUtils::isMangled(rustSym));
  const std::string cleaned = DemangleUtils::demangleWithCleanup(rustSym);
  EXPECT_EQ(cleaned.find("17h0123456789abcdef"), std::string::npos);
  EXPECT_NE(cleaned.find("drop_in_place"), std::string::npos);
}

TEST(UtilsOptimizationCorrectnessTest,
     PackedTypeLayoutZeroSizeFieldsAndConcurrency) {
  llvm::LLVMContext ctx;
  auto *i32 = llvm::Type::getInt32Ty(ctx);
  auto *emptyStruct = llvm::StructType::get(ctx, {});
  auto *s = llvm::StructType::get(ctx, {emptyStruct, i32, emptyStruct, i32});

  // Build a 32-level nested DAG where naive recursion would take 2^32 steps.
  llvm::Type *cur = s;
  for (int i = 0; i < 32; ++i)
    cur = llvm::StructType::get(ctx, {cur, cur});

  lotus::PackedTypeLayout layout(64);
  EXPECT_EQ(layout.getTypeSizeInBits(s), 64u);
  EXPECT_EQ(layout.getElementOffsetInBits(s, 0), 0u);
  EXPECT_EQ(layout.getElementOffsetInBits(s, 1), 0u);
  EXPECT_EQ(layout.getElementOffsetInBits(s, 2), 32u);
  EXPECT_EQ(layout.getElementOffsetInBits(s, 3), 32u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 0), 0u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 16), 1u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 32), 2u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 48), 3u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 64), 4u);
  EXPECT_EQ(layout.getElementContainingOffset(s, 65), 0u);

  const uint64_t expectedDagBits = 64ULL << 32;
  std::vector<std::thread> threads;
  std::atomic<int> ok{0};
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 50; ++i) {
        if (layout.getTypeSizeInBits(cur) == expectedDagBits)
          ok.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto &th : threads)
    th.join();
  EXPECT_EQ(ok.load(), 200);
}

TEST(UtilsOptimizationCorrectnessTest, StringUtilsFormatLongNoTrailingNull) {
  std::string longStr(400, 'x');
  std::string formatted = format_str("%s-%d", longStr.c_str(), 42);
  EXPECT_EQ(formatted.size(), 403u);
  EXPECT_EQ(formatted.back(), '2');
  EXPECT_EQ(formatted.find('\0'), std::string::npos);

  EXPECT_EQ(to_binary_string(0), "");
  EXPECT_EQ(to_binary_string(1), "1");
  EXPECT_EQ(to_binary_string(0xff), "11111111");
  EXPECT_EQ(html_escape_string("plain"), "plain");
}

TEST(UtilsOptimizationCorrectnessTest, PcombEdgeCasesAndCombinators) {
  // StringParser near EOF must not over-read.
  auto sp = pcomb::str("hello");
  auto rShort = sp.parse(pcomb::InputStream("he"));
  EXPECT_FALSE(rShort.success());
  auto rEmpty = sp.parse(pcomb::InputStream(""));
  EXPECT_FALSE(rEmpty.success());

  // RegexParser on non-NUL-terminated StringRef slice with parenthesized group.
  const char rawBuf[] = {'a', 'b', 'a', 'b', 'a', 'b'};
  llvm::StringRef slice(rawBuf, 4); // "abab" without NUL
  auto rp = pcomb::regex("(ab)+");
  auto rReg = rp.parse(pcomb::InputStream(slice));
  ASSERT_TRUE(rReg.success());
  EXPECT_EQ(rReg.getOutput(), "abab");
  EXPECT_TRUE(rReg.getInputStream().isEOF());

  // TokenParser line/column tracking + SeqParser + ManyParser composition.
  auto ident = pcomb::token(pcomb::regex("[a-z]+"));
  auto parser = pcomb::seq(pcomb::token(pcomb::str("let")),
                           pcomb::many(ident, 1));
  auto rSeq = parser.parse(pcomb::InputStream("  \n  let  foo bar"));
  ASSERT_TRUE(rSeq.success());
  EXPECT_EQ(std::get<0>(rSeq.getOutput()), "let");
  ASSERT_EQ(std::get<1>(rSeq.getOutput()).size(), 2u);
  EXPECT_EQ(std::get<1>(rSeq.getOutput())[0], "foo");
  EXPECT_EQ(std::get<1>(rSeq.getOutput())[1], "bar");

  // SeqParser failure preserves stream right before failing parser.
  auto rFail = parser.parse(pcomb::InputStream("let 123"));
  EXPECT_FALSE(rFail.success());
  EXPECT_EQ(rFail.getInputStream().getStringRef(), " 123");
}

TEST(UtilsOptimizationCorrectnessTest, Json11TypesUnicodeAndBounds) {
  std::string err;
  auto j = json11::Json::parse(
      R"({"n":null,"b":true,"i":-42,"d":3.5,"s":"hi\n\"\\","u":"\uD83D\uDE00","a":[1,2.0,false]})",
      err);
  ASSERT_TRUE(err.empty()) << err;
  EXPECT_TRUE(j["n"].is_null());
  EXPECT_TRUE(j["b"].bool_value());
  EXPECT_EQ(j["i"].int_value(), -42);
  EXPECT_DOUBLE_EQ(j["d"].number_value(), 3.5);
  EXPECT_EQ(j["s"].string_value(), "hi\n\"\\");
  EXPECT_EQ(j["u"].string_value(), "\xF0\x9F\x98\x80");
  // int vs double equality and ordering parity
  EXPECT_EQ(json11::Json(2), json11::Json(2.0));
  EXPECT_FALSE(json11::Json(2) < json11::Json(2.0));
  EXPECT_FALSE(json11::Json(2.0) < json11::Json(2));
  EXPECT_LT(json11::Json(1), json11::Json(1.5));

  // Trailing 0xe2 byte must not read past end of string in dump().
  std::string trailE2 = "abc";
  trailE2.push_back(static_cast<char>(0xe2));
  std::string dumpedE2 = json11::Json(trailE2).dump();
  EXPECT_EQ(dumpedE2.size(), 6u);

  // U+2028 / U+2029 line separator escaping.
  std::string lineSep = "a\xE2\x80\xA8" "b\xE2\x80\xA9" "c";
  EXPECT_EQ(json11::Json(lineSep).dump(), "\"a\\u2028b\\u2029c\"");

  // Null const char* handling & comment parsing.
  EXPECT_TRUE(json11::Json::parse(static_cast<const char *>(nullptr), err)
                  .is_null());
  EXPECT_EQ(err, "null input");
  err.clear();
  auto jc = json11::Json::parse("/* c */ [1, // line\n 2]", err,
                                json11::JsonParse::COMMENTS);
  ASSERT_TRUE(err.empty()) << err;
  EXPECT_EQ(jc.array_items().size(), 2u);
  EXPECT_EQ(jc[1].int_value(), 2);
}

TEST(UtilsOptimizationCorrectnessTest, SExprRoundTripDeepNestingAndEOF) {
  // Bare atom followed by EOF (previously triggered putback(EOF) failbit).
  {
    std::istringstream iss("hello");
    SExpr expr;
    iss >> expr;
    EXPECT_FALSE(iss.fail());
    EXPECT_EQ(expr.kind(), SExpr::TOKEN);
    EXPECT_EQ(expr.token().name, "hello");
  }

  // Signed integers vs bare signs.
  {
    std::istringstream iss("(+42 -7 + - foo)");
    SExpr expr;
    iss >> expr;
    ASSERT_EQ(expr.kind(), SExpr::LIST);
    const auto &elems = expr.list().elems;
    ASSERT_EQ(elems.size(), 5u);
    EXPECT_EQ(elems[0].kind(), SExpr::INT);
    EXPECT_EQ(elems[0].num().value, 42);
    EXPECT_EQ(elems[1].kind(), SExpr::INT);
    EXPECT_EQ(elems[1].num().value, -7);
    EXPECT_EQ(elems[2].kind(), SExpr::TOKEN);
    EXPECT_EQ(elems[2].token().name, "+");
    EXPECT_EQ(elems[3].kind(), SExpr::TOKEN);
    EXPECT_EQ(elems[3].token().name, "-");
    EXPECT_EQ(elems[4].kind(), SExpr::TOKEN);
    EXPECT_EQ(elems[4].token().name, "foo");
    std::ostringstream oss;
    oss << expr;
    EXPECT_EQ(oss.str(), "(42 -7 + - foo)");
  }

  // Deep nesting (2000 levels) handled iteratively without stack overflow.
  {
    std::string deep(2000, '(');
    deep += "x 1";
    deep.append(2000, ')');
    std::istringstream iss(deep);
    SExpr expr;
    iss >> expr;
    std::ostringstream oss;
    oss << expr;
    EXPECT_EQ(oss.str(), deep);
  }

  // Error reporting parity.
  {
    std::istringstream empty("   ");
    SExpr expr;
    EXPECT_THROW(empty >> expr, std::logic_error);
    std::istringstream bad(")");
    EXPECT_THROW(bad >> expr, std::logic_error);
  }
}

TEST(UtilsOptimizationCorrectnessTest, CJsonPrintAndRoundTrip) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddNullToObject(root, "null");
  cJSON_AddBoolToObject(root, "t", 1);
  cJSON_AddBoolToObject(root, "f", 0);
  cJSON_AddNumberToObject(root, "zero", 0);
  cJSON_AddNumberToObject(root, "neg", -123456);
  cJSON_AddNumberToObject(root, "min", INT_MIN);
  cJSON_AddNumberToObject(root, "dbl", 3.141592653589793);
  cJSON_AddStringToObject(root, "str", "a\"b\\c\n\x01");
  cJSON *arr = cJSON_AddArrayToObject(root, "arr");
  cJSON_AddItemToArray(arr, cJSON_CreateNumber(7));
  cJSON_AddItemToArray(arr, cJSON_CreateString("ok"));

  char *unfmt = cJSON_PrintUnformatted(root);
  ASSERT_NE(unfmt, nullptr);
  cJSON *parsed = cJSON_Parse(unfmt);
  ASSERT_NE(parsed, nullptr);
  EXPECT_TRUE(cJSON_Compare(root, parsed, 1));
  cJSON_Delete(parsed);
  cJSON_free(unfmt);

  char *fmt = cJSON_Print(root);
  ASSERT_NE(fmt, nullptr);
  cJSON *parsedFmt = cJSON_Parse(fmt);
  ASSERT_NE(parsedFmt, nullptr);
  EXPECT_TRUE(cJSON_Compare(root, parsedFmt, 1));
  cJSON_Delete(parsedFmt);
  cJSON_free(fmt);

  cJSON_AddRawToObject(root, "raw", "[1,2]");
  char *withRaw = cJSON_PrintUnformatted(root);
  ASSERT_NE(withRaw, nullptr);
  EXPECT_NE(std::string(withRaw).find("\"raw\":[1,2]"), std::string::npos);
  cJSON_free(withRaw);
  cJSON_Delete(root);
}

TEST(UtilsOptimizationCorrectnessTest, TimerAndShardedMapPointerDistribution) {
  bool fired = false;
  Timer timer(0.0, [&] { fired = true; }, 4);
  for (int i = 0; i < 4; ++i) {
    timer.check();
    EXPECT_FALSE(fired);
  }
  timer.check();
  EXPECT_TRUE(fired);

  lotus::ShardedMap<const int *, std::set<int>> smap;
  std::vector<int> keys(256);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 256; ++i) {
        smap.union_with(&keys[i], t);
        smap.union_with(&keys[i], t + 10);
      }
    });
  }
  for (auto &th : threads)
    th.join();

  EXPECT_EQ(smap.size(), 256u);
  size_t visited = 0;
  smap.for_each([&](const auto &kv) {
    EXPECT_EQ(kv.second.size(), 8u);
    ++visited;
  });
  EXPECT_EQ(visited, 256u);
  smap.clear();
  EXPECT_EQ(smap.size(), 0u);
}

} // namespace
