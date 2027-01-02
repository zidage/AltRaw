//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "storage/store/brush/brush_store.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "edit/graph/pipeline_document.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/ai_mask_asset_references.hpp"
#include "edit/mask/mask_model.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/store/storage_session.hpp"
#include "support/test_temp_directory.hpp"

namespace altraw {
namespace {
constexpr Extent2D kReference{6000, 4000};

auto               Tile(int x, int y, std::uint8_t value, std::uint32_t side = 256) -> BrushTile {
  BrushTile tile{x, y, {}};
  tile.asset.descriptor.extent = {side, side};
  tile.asset.pixels.assign(side * side, value);
  tile.asset.key = MakeMaskAssetKey(tile.asset.descriptor, tile.asset.pixels);
  return tile;
}
auto Stroke(int id, BrushStrokeMode mode = BrushStrokeMode::Paint) -> BrushStroke {
  return MakeBrushStroke(StrokeId{std::to_string(id)}, mode, {{2, 3, 4, 1, 1}});
}

class BrushStoreTest : public ::testing::Test {
 protected:
  test::TestTempDirectory   dir_;
  std::filesystem::path     path_ = dir_ / "brush.db";
  std::unique_ptr<Database> db_   = std::make_unique<Database>(path_);

  void                      Execute(std::string sql) {
    auto guard = db_->GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::execute(guard.conn_, duckorm::expr::raw(sql));
  }
  auto Count(std::string table = "BrushObject") {
    auto guard = db_->GetConnectionGuard();
    auto lock  = guard.Lock();
    return duckorm::select_int64(guard.conn_, duckorm::expr::raw("SELECT count(*) FROM " + table))
        .value();
  }
  auto Put(std::string_view parent, int id, const std::vector<BrushTile>& changes,
           BrushStrokeMode mode = BrushStrokeMode::Paint) {
    return StorageSession(*db_).Brushes().PutStroke(parent, kReference, Stroke(id, mode), changes);
  }
  auto Read(std::string_view key) { return StorageSession(*db_).Brushes().ReadRaster(key); }
};

TEST_F(BrushStoreTest, UnpaintedMaskReopensAndTheFirstStrokeHasNoPredecessor) {
  const auto key = StorageSession(*db_).Brushes().PutEmpty(kReference);
  EXPECT_EQ(Count(), 2);
  EXPECT_EQ(Count("MaskAsset"), 0);
  db_.reset();
  db_              = std::make_unique<Database>(path_);
  const auto blank = Read(key);
  EXPECT_TRUE(blank.state.tip.empty());
  EXPECT_TRUE(blank.rows.empty());
  EXPECT_TRUE(blank.tiles.empty());
  EXPECT_EQ(blank.state.reference, kReference);
  {
    StorageSession session(*db_);
    auto&          store = session.Brushes();
    store.CheckTip(key);
    EXPECT_EQ(store.CoverageRoot(key), store.CoverageRoot({}));
    std::set<MaskAssetKey> assets;
    const auto             live = store.Trace({key}, assets);
    EXPECT_EQ(live.size(), 2u);
    EXPECT_TRUE(live.contains(key));
    EXPECT_TRUE(live.contains(blank.state.root));
    EXPECT_TRUE(assets.empty());
  }
  const auto first   = Put(key, 1, {Tile(0, 0, 90)}).value();
  const auto painted = Read(first);
  ASSERT_FALSE(painted.state.tip.empty());
  EXPECT_TRUE(StorageSession(*db_).Brushes().ReadStroke(painted.state.tip).previous.empty());
  EXPECT_TRUE(Read(key).rows.empty());
  auto invalid = painted.state;
  invalid.tip.clear();
  EXPECT_THROW(EncodeBrushState(invalid), std::runtime_error);
  const auto erased = Put(first, 2, {Tile(0, 0, 0)}, BrushStrokeMode::Erase).value();
  EXPECT_TRUE(Read(erased).rows.empty());
  EXPECT_FALSE(Read(erased).state.tip.empty());
}

TEST_F(BrushStoreTest, ReopenAndBranchShareUnchangedRowsAndStrokeTips) {
  const auto a = Put("", 1, {Tile(-1, 0, 12), Tile(0, 1, 13)}).value();
  EXPECT_EQ(Count(), 5);
  const auto b = Put(a, 2, {Tile(-1, 0, 14), Tile(0, 1, 13)}).value();
  EXPECT_EQ(Count(), 9);
  EXPECT_EQ(Count("MaskAsset"), 3);
  const auto c = Put(a, 3, {Tile(-1, 0, 0)}, BrushStrokeMode::Erase).value();
  EXPECT_EQ(Count(), 12);
  db_.reset();
  db_                 = std::make_unique<Database>(path_);
  const auto original = Read(a);
  const auto branch   = Read(c);
  EXPECT_EQ(original.rows.at(1), branch.rows.at(1));
  EXPECT_FALSE(branch.rows.contains(0));
  EXPECT_NE(Read(b).rows.at(0), original.rows.at(0));
  EXPECT_EQ(branch.state.raster, (Extent2D{4096, 2731}));
  const auto other   = Read(b);
  auto       session = StorageSession(*db_);
  auto       erase   = session.Brushes().ReadStroke(branch.state.tip);
  EXPECT_EQ(erase.previous, original.state.tip);
  EXPECT_EQ(erase.stroke, Stroke(3, BrushStrokeMode::Erase));
  EXPECT_EQ(session.Brushes().ReadStroke(other.state.tip).previous, original.state.tip);
}

TEST_F(BrushStoreTest, ExistingDatabaseGainsEmptyBrushTableWithoutChangingAiAssets) {
  const auto asset = Tile(0, 0, 20).asset;
  ASSERT_TRUE(StorageSession(*db_).MaskAssets().Put(asset));
  Execute("DROP TABLE BrushObject");
  db_.reset();
  db_ = std::make_unique<Database>(path_);
  EXPECT_EQ(Count(), 0);
  const auto key = Put("", 1, {Tile(0, 0, 20)}).value();
  EXPECT_EQ(Read(key).tiles.front().pixels, asset.pixels);
  EXPECT_EQ(Count("MaskAsset"), 1);
}

TEST_F(BrushStoreTest, ZeroAndIdenticalTilesCreateNoObjects) {
  EXPECT_FALSE(Put("", 1, {Tile(0, 0, 0)}, BrushStrokeMode::Erase));
  EXPECT_EQ(Count(), 0);
  auto key = Put("", 1, {Tile(1, -2, 5), Tile(0, 0, 5)}).value();
  EXPECT_EQ(Count("MaskAsset"), 1);
  EXPECT_FALSE(Put(key, 2, {Tile(1, -2, 5)}));
  EXPECT_EQ(Count(), 5);
  EXPECT_THROW(Put(key, 2, {Tile(1, 0, 4), Tile(1, 0, 5)}), std::invalid_argument);
  auto cleared = Put(key, 3, {Tile(1, -2, 0), Tile(0, 0, 0)}, BrushStrokeMode::Erase).value();
  EXPECT_TRUE(Read(cleared).tiles.empty());
  EXPECT_EQ(Read(key).rows.size(), 2u);
}

TEST_F(BrushStoreTest, FailedLastTilePublishesNoRoot) {
  const auto             parent = Put("", 1, {Tile(0, 0, 1)}).value();
  const auto             before = Count();
  std::vector<BrushTile> tiles;
  for (int i = 0; i < 33; ++i) tiles.push_back(Tile(i, 1, static_cast<std::uint8_t>(i + 2)));
  tiles.back().asset.pixels[0] ^= 1;
  EXPECT_THROW(Put(parent, 2, tiles), std::runtime_error);
  EXPECT_EQ(Count(), before);
  EXPECT_EQ(Count("MaskAsset"), 1);
  EXPECT_EQ(Read(parent).tiles.front().pixels.front(), 1);
}

TEST_F(BrushStoreTest, CorruptTileCannotBeReadOrReused) {
  const auto key = Put("", 1, {Tile(0, 0, 3)}).value();
  Execute("UPDATE MaskAsset SET data='bad'::BLOB");
  EXPECT_THROW(Read(key), std::runtime_error);
  EXPECT_THROW(Put("", 2, {Tile(1, 0, 3)}), std::runtime_error);
  EXPECT_THROW(Put(key, 2, {Tile(0, 0, 3)}), std::runtime_error);
  EXPECT_EQ(Count(), 4);
  Execute("DELETE FROM MaskAsset");
  EXPECT_THROW(Read(key), std::runtime_error);
}

TEST_F(BrushStoreTest, DamagedStrokeStopsCleanupWithoutReplayingOnRasterRead) {
  const auto key = Put("", 1, {Tile(0, 0, 3)}).value();
  const auto tip = Read(key).state.tip;
  Execute("UPDATE BrushObject SET data='bad'::BLOB WHERE object_key='" + tip + "'");
  EXPECT_EQ(Read(key).tiles.size(), 1u);
  EXPECT_THROW(Put(key, 2, {Tile(0, 0, 4)}), std::runtime_error);
  std::set<MaskAssetKey> assets;
  EXPECT_THROW(StorageSession(*db_).Brushes().Trace({key}, assets), std::runtime_error);
  EXPECT_THROW(Put("", 1, {Tile(0, 0, 3)}), std::runtime_error);
  EXPECT_EQ(Count(), 4);
}

TEST_F(BrushStoreTest, ReusedRowMustStillMatchItsKey) {
  const auto key = Put("", 1, {Tile(0, 0, 7)}).value();
  Execute("UPDATE BrushObject SET data='bad'::BLOB WHERE left(hex(data),2)='43'");
  EXPECT_THROW(Put("", 2, {Tile(0, 0, 7)}), std::runtime_error);
  EXPECT_THROW(Read(key), std::runtime_error);
  EXPECT_EQ(Count(), 4);
}

TEST_F(BrushStoreTest, MissingRowAndDamagedStateRejectColdRead) {
  const auto key  = Put("", 1, {Tile(0, 0, 3)}).value();
  const auto root = Read(key).state.root;
  Execute("DELETE FROM BrushObject WHERE object_key NOT IN ('" + key + "','" + root + "')");
  EXPECT_THROW(Read(key), std::runtime_error);
  Execute("UPDATE BrushObject SET data='bad'::BLOB WHERE object_key='" + key + "'");
  EXPECT_THROW(Read(key), std::runtime_error);
}

TEST_F(BrushStoreTest, CleanupRetainsSharedVersionsAndRemovesAbandonedBranch) {
  const auto     base       = Put("", 1, {Tile(0, 0, 1), Tile(1, 1, 2)}).value();
  const auto     left       = Put(base, 2, {Tile(0, 0, 3)}).value();
  const auto     right      = Put(base, 3, {Tile(0, 0, 4)}).value();
  const auto     abandoned  = Put(base, 4, {Tile(0, 0, 5)}).value();
  const auto     shared_tip = Read(base).state.tip;
  MaskReferences live;
  live.brush = {left, right};
  {
    StorageSession         session(*db_);
    std::set<MaskAssetKey> tiles;
    const auto             objects = session.Brushes().Trace(live.brush, tiles);
    EXPECT_EQ(tiles.size(), 3u);
    EXPECT_TRUE(objects.contains(shared_tip));
    EXPECT_FALSE(objects.contains(abandoned));
    EXPECT_EQ(session.MaskAssets().CheckReferences(live, true), 2u);
    EXPECT_EQ(session.Brushes().ReadStroke(shared_tip).previous, "");
  }
  EXPECT_EQ(Count("MaskAsset"), 3);
  EXPECT_EQ(Read(left).rows.at(1), Read(right).rows.at(1));
  EXPECT_THROW(Read(abandoned), std::runtime_error);
}

TEST_F(BrushStoreTest, ReopenUsesNoStrokeReplay) {
  auto       first    = Put("", 1, {Tile(0, 0, 7)}).value();
  const auto tip      = Read(first).state.tip;
  auto       last     = Put(first, 2, {Tile(1, 0, 9)}).value();
  const auto expected = BrushRasterPixels(Read(last));
  Execute("DELETE FROM BrushObject WHERE object_key='" + tip + "'");
  db_.reset();
  db_ = std::make_unique<Database>(path_);
  EXPECT_EQ(BrushRasterPixels(Read(last)), expected);
  std::set<MaskAssetKey> tiles;
  EXPECT_THROW(StorageSession(*db_).Brushes().Trace({last}, tiles), std::runtime_error);
}

TEST_F(BrushStoreTest, DocumentSizeIgnoresDabCount) {
  auto      document = CreateDefaultPipelineDocument();
  MaskModel mask;
  mask.id     = MaskId{"brush"};
  auto key    = Put("", 1, {Tile(0, 0, 1)}).value();
  mask.source = BrushMaskSource{key};
  document.PrimaryGrade()->AddMask(mask, 0);
  const auto  first      = document.ToJson().dump();
  std::size_t batch_size = 0;
  for (int i = 2; i <= 1000; ++i) {
    auto next = Put(key, i, {Tile(0, 0, static_cast<std::uint8_t>(2 - i % 2))},
                    i % 2 ? BrushStrokeMode::Erase : BrushStrokeMode::Paint);
    ASSERT_TRUE(next) << i;
    ReplaceMaskSourceChange replace;
    replace.node_id       = document.PrimaryGrade()->Id();
    replace.mask_id       = mask.id;
    replace.before_source = MaskSourceToJson(BrushMaskSource{key});
    replace.after_source  = MaskSourceToJson(BrushMaskSource{*next});
    auto batch = PipelineEditBatch::Make(PipelineEditOperationKind::ReplaceMaskSource, {replace},
                                         "history.operation.replace_mask_source");
    const auto size = batch.CanonicalJSON().dump().size();
    if (i == 2) batch_size = size;
    ASSERT_EQ(size, batch_size);
    key = *next;
  }
  auto last   = CreateDefaultPipelineDocument();
  mask.source = BrushMaskSource{key};
  last.PrimaryGrade()->AddMask(mask, 0);
  EXPECT_EQ(first.size(), last.ToJson().dump().size());
  EXPECT_EQ(first.find("strokes"), std::string::npos);
  EXPECT_EQ(Count("MaskAsset"), 2);
  EXPECT_EQ(Count(), 2004);
  EXPECT_EQ(Read(key).tiles.size(), 1u);
}
}  // namespace
}  // namespace altraw
