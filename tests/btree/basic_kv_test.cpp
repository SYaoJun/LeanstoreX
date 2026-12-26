#include "common/lean_test_suite.hpp"
#include "leanstore/btree/basic_kv.hpp"
#include "leanstore/buffer/tree_registry.hpp"
#include "leanstore/c/types.h"
#include "leanstore/lean_btree.hpp"
#include "leanstore/lean_cursor.hpp"
#include "leanstore/lean_session.hpp"
#include "leanstore/lean_store.hpp"
#include "leanstore/table/encoding.hpp"
#include "leanstore/table/table.hpp"

#include <gtest/gtest.h>

#include <format>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace leanstore::test {

namespace {
auto ReadString(LeanBTree& tree, const std::string& key) -> Optional<std::string> {
  auto res = tree.Lookup(key);
  if (!res) {
    return std::nullopt;
  }
  return std::string(reinterpret_cast<const char*>(res.value().data()), res.value().size());
}
} // namespace

class BasicKVTest : public LeanTestSuite {
protected:
  std::unique_ptr<LeanStore> store_;
  Optional<LeanSession> s0_;
  Optional<LeanSession> s1_;

  void SetUp() override {
    auto* option = lean_store_option_create(TestCaseStoreDir().c_str());
    option->create_from_scratch_ = true;
    option->worker_threads_ = 2;
    auto opened = LeanStore::Open(option);
    ASSERT_TRUE(opened);
    store_ = std::move(opened.value());
    s0_ = store_->Connect();
    s1_ = store_->Connect();
  }
};

TEST_F(BasicKVTest, BasicKVCreate) {
  auto c1 = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(c1);
  auto c2 = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_FALSE(c2);
  auto c3 = s1_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_FALSE(c3);
  auto c4 = s0_->CreateBTree("testTree2", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(c4);
}

TEST_F(BasicKVTest, BasicKVInsertAndLookup) {
  auto created = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(created);
  auto t0 = std::move(created.value());
  auto got = s1_->GetBTree("testTree1");
  ASSERT_TRUE(got);
  auto t1 = std::move(got.value());

  std::vector<std::pair<std::string, std::string>> kv;
  for (size_t i = 0; i < 10; ++i) {
    kv.emplace_back("key_" + std::to_string(i), "val_" + std::to_string(i));
  }

  for (const auto& [k, v] : kv) {
    ASSERT_TRUE(t0.Insert(k, v));
  }
  for (const auto& [k, v] : kv) {
    ASSERT_EQ(*ReadString(t0, k), v);
    ASSERT_EQ(*ReadString(t1, k), v);
  }
}

TEST_F(BasicKVTest, BasicKVInsertDuplicatedKey) {
  auto created = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(created);
  auto t0 = std::move(created.value());
  ASSERT_TRUE(t0.Insert("dup", "v1"));
  ASSERT_FALSE(t0.Insert("dup", "v2"));
}

TEST_F(BasicKVTest, BasicKVScanAscAndScanDesc) {
  auto created = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(created);
  auto tree = std::move(created.value());
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(tree.Insert(std::format("k{:02d}", i), std::format("v{:02d}", i)));
  }

  auto c1 = tree.OpenCursor();
  int asc = 0;
  if (c1.SeekToFirst()) {
    do {
      asc++;
    } while (c1.Next());
  }
  ASSERT_EQ(asc, 10);

  auto c2 = tree.OpenCursor();
  int desc = 0;
  if (c2.SeekToLast()) {
    do {
      desc++;
    } while (c2.Prev());
  }
  ASSERT_EQ(desc, 10);
}

TEST_F(BasicKVTest, SameKeyInsertRemoveMultiTimes) {
  auto created = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(created);
  auto tree = std::move(created.value());

  for (size_t i = 0; i < 1000; ++i) {
    ASSERT_TRUE(tree.Insert("key_" + std::to_string(i), "val_" + std::to_string(i)));
  }

  for (size_t i = 0; i < 100; ++i) {
    ASSERT_TRUE(tree.Remove("key_500"));
    ASSERT_TRUE(tree.Insert("key_500", "val_500"));
  }

  auto cursor = tree.OpenCursor();
  size_t count = 0;
  if (cursor.SeekToFirst()) {
    do {
      count++;
    } while (cursor.Next());
  }
  ASSERT_EQ(count, 1000u);
}

TEST_F(BasicKVTest, PrefixLookup) {
  auto created = s0_->CreateBTree("testTree1", LEAN_BTREE_TYPE_ATOMIC);
  ASSERT_TRUE(created);
  auto tree = std::move(created.value());

  for (size_t i = 0; i < 10; ++i) {
    ASSERT_TRUE(tree.Insert("prefix_key_" + std::to_string(i), "v" + std::to_string(i)));
  }
  for (size_t i = 0; i < 10; ++i) {
    ASSERT_TRUE(tree.Insert("other_key_" + std::to_string(i), "o" + std::to_string(i)));
  }

  size_t matched = 0;
  for (size_t i = 0; i < 10; ++i) {
    if (tree.Lookup("prefix_key_" + std::to_string(i))) {
      matched++;
    }
  }
  ASSERT_EQ(matched, 10u);
  ASSERT_FALSE(tree.Lookup("prefix_kex_0"));
}

TEST_F(BasicKVTest, PrefixLookupVeryLongPrefixDoesNotMatch) {
  auto created =
      BasicKV::Create(store_.get(), "test_tree_long_prefix",
                      lean_btree_config{.enable_wal_ = false, .use_bulk_insert_ = false});
  ASSERT_TRUE(created);
  auto* tree = created.value();
  ASSERT_EQ(tree->Insert(Slice("a/00"), Slice("v0")), OpCode::kOK);

  std::string long_prefix = "a/";
  long_prefix.resize(65536, '\0');
  size_t matched = 0;
  auto rc = tree->PrefixLookup(Slice(long_prefix), [&](Slice, Slice) { matched++; });
  EXPECT_EQ(rc, OpCode::kNotFound);
  EXPECT_EQ(matched, 0U);
}

TEST_F(BasicKVTest, ColumnStorePrefixLookupScanAndCount) {
  auto schema_res = TableSchema::Create(
      {
          {.name_ = "k", .type_ = ColumnType::kBinary, .nullable_ = false, .fixed_length_ = 0},
          {.name_ = "v", .type_ = ColumnType::kBinary, .nullable_ = false, .fixed_length_ = 0},
      },
      {0});
  ASSERT_TRUE(schema_res);
  auto def_res =
      TableDefinition::Create("test_column_prefix_tree", std::move(schema_res.value()),
                              lean_btree_type::LEAN_BTREE_TYPE_ATOMIC,
                              lean_btree_config{.enable_wal_ = false, .use_bulk_insert_ = false});
  ASSERT_TRUE(def_res);
  const auto& def = def_res.value();

  auto table_res = Table::Create(store_.get(), def);
  ASSERT_TRUE(table_res);
  auto table = std::move(table_res.value());

  TableCodec codec(def);
  struct EncodedRow {
    std::string key_;
    std::string value_;
  };
  std::vector<EncodedRow> encoded_rows;

  auto make_key = [](char prefix, size_t i) { return std::format("{}/{:062d}", prefix, i); };
  auto make_value = [](char prefix, size_t i) {
    std::string value = std::format("value-{}-{:04d}", prefix, i);
    value.resize(256, prefix);
    return value;
  };
  auto insert_row = [&](char prefix, size_t i) {
    std::string key = make_key(prefix, i);
    std::string value = make_value(prefix, i);
    lean_datum cols[2];
    bool nulls[2] = {false, false};
    cols[0].str = lean_str_view{.data = key.data(), .size = key.size()};
    cols[1].str = lean_str_view{.data = value.data(), .size = value.size()};
    lean_row row{.columns = cols, .nulls = nulls, .num_columns = 2};
    auto encoded_res = codec.Encode(&row);
    ASSERT_TRUE(encoded_res);
    encoded_rows.push_back({encoded_res.value().key_, encoded_res.value().value_});
    ASSERT_EQ(table->Insert(&row), OpCode::kOK);
  };

  const size_t a_rows = 32;
  const size_t b_rows = 8;
  for (size_t i = 0; i < a_rows; ++i) {
    insert_row('a', i);
  }
  for (size_t i = 0; i < b_rows; ++i) {
    insert_row('b', i);
  }

  auto stats_res = table->BuildColumnStore(
      {.max_rows_per_block_ = 4, .max_block_bytes_ = 0, .target_height_ = 0});
  ASSERT_TRUE(stats_res);
  EXPECT_EQ(stats_res.value().row_count_, encoded_rows.size());

  auto* managed = store_->tree_registry_->GetTree("test_column_prefix_tree");
  ASSERT_NE(managed, nullptr);
  auto* tree = dynamic_cast<BasicKV*>(managed);
  ASSERT_NE(tree, nullptr);

  EXPECT_EQ(tree->CountEntries(), encoded_rows.size());

  auto encode_key = [&](const std::string& key) {
    lean_datum cols[2];
    bool nulls[2] = {false, true};
    cols[0].str = lean_str_view{.data = key.data(), .size = key.size()};
    cols[1].str = lean_str_view{.data = nullptr, .size = 0};
    lean_row row{.columns = cols, .nulls = nulls, .num_columns = 2};
    return codec.EncodeKey(&row);
  };

  // PrefixLookup over column leaves must return the matching rows only.
  std::string prefix = encoded_rows[0].key_.substr(0, 4 + 2);
  std::vector<EncodedRow> prefixed;
  auto prefix_rc = tree->PrefixLookup(Slice(prefix), [&](Slice key, Slice val) {
    prefixed.push_back({std::string(reinterpret_cast<const char*>(key.data()), key.size()),
                        std::string(reinterpret_cast<const char*>(val.data()), val.size())});
  });
  ASSERT_EQ(prefix_rc, OpCode::kOK);
  ASSERT_EQ(prefixed.size(), a_rows);
  for (size_t i = 0; i < prefixed.size(); ++i) {
    EXPECT_EQ(prefixed[i].key_, encoded_rows[i].key_) << "row=" << i;
    EXPECT_EQ(prefixed[i].value_, encoded_rows[i].value_) << "row=" << i;
  }

  // PrefixLookupForPrev returns the exact key when it exists.
  auto exact_key = encode_key(make_key('a', 5));
  ASSERT_TRUE(exact_key);
  std::string prev_key;
  std::string prev_value;
  auto exact_rc = tree->PrefixLookupForPrev(exact_key.value(), [&](Slice key, Slice val) {
    prev_key.assign(reinterpret_cast<const char*>(key.data()), key.size());
    prev_value.assign(reinterpret_cast<const char*>(val.data()), val.size());
  });
  ASSERT_EQ(exact_rc, OpCode::kOK);
  EXPECT_EQ(prev_key, encoded_rows[5].key_);
  EXPECT_EQ(prev_value, encoded_rows[5].value_);

  // Missing key returns its predecessor across column blocks.
  auto missing_key = encode_key(make_key('a', 99));
  ASSERT_TRUE(missing_key);
  prev_key.clear();
  prev_value.clear();
  auto prev_rc = tree->PrefixLookupForPrev(missing_key.value(), [&](Slice key, Slice val) {
    prev_key.assign(reinterpret_cast<const char*>(key.data()), key.size());
    prev_value.assign(reinterpret_cast<const char*>(val.data()), val.size());
  });
  ASSERT_EQ(prev_rc, OpCode::kOK);
  EXPECT_EQ(prev_key, encoded_rows[a_rows - 1].key_);
  EXPECT_EQ(prev_value, encoded_rows[a_rows - 1].value_);

  // ScanAsc starts at the requested key and walks through column and row encodings.
  auto start_key = encode_key(make_key('a', 18));
  ASSERT_TRUE(start_key);
  std::vector<std::string> asc_keys;
  auto asc_rc = tree->ScanAsc(start_key.value(), [&](Slice key, Slice) {
    asc_keys.emplace_back(reinterpret_cast<const char*>(key.data()), key.size());
    return true;
  });
  ASSERT_EQ(asc_rc, OpCode::kOK);
  ASSERT_EQ(asc_keys.size(), encoded_rows.size() - 18);
  for (size_t i = 0; i < asc_keys.size(); ++i) {
    EXPECT_EQ(asc_keys[i], encoded_rows[18 + i].key_) << "row=" << i;
  }

  // ScanDesc returns rows <= the requested key in reverse order.
  std::vector<std::string> desc_keys;
  auto desc_rc = tree->ScanDesc(start_key.value(), [&](Slice key, Slice) {
    desc_keys.emplace_back(reinterpret_cast<const char*>(key.data()), key.size());
    return true;
  });
  ASSERT_EQ(desc_rc, OpCode::kOK);
  ASSERT_EQ(desc_keys.size(), 19U);
  for (size_t i = 0; i < desc_keys.size(); ++i) {
    EXPECT_EQ(desc_keys[i], encoded_rows[18 - i].key_) << "row=" << i;
  }
}

} // namespace leanstore::test
