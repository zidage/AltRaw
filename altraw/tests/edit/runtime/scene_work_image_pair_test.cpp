//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>

#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/scene_work_image_pool.hpp"
#include "edit/runtime/texture_format.hpp"

namespace altraw {
namespace {

struct HostSceneWorkBackend {
  class SceneWorkImage {
   public:
    SceneWorkImage() = default;
    SceneWorkImage(std::uint32_t width, std::uint32_t height, std::uint64_t id)
        : width_(width), height_(height), resource_id_(id),
          bytes_(static_cast<std::size_t>(width) * height *
                 TextureFormatBytesPerPixel(TextureFormat::Rgba32f)) {}

    SceneWorkImage(const SceneWorkImage&)                    = delete;
    auto operator=(const SceneWorkImage&) -> SceneWorkImage& = delete;
    SceneWorkImage(SceneWorkImage&&)                         = default;
    auto operator=(SceneWorkImage&&) -> SceneWorkImage&      = default;

    [[nodiscard]] auto Width() const -> std::uint32_t { return width_; }
    [[nodiscard]] auto Height() const -> std::uint32_t { return height_; }
    [[nodiscard]] auto Format() const -> TextureFormat { return TextureFormat::Rgba32f; }
    [[nodiscard]] auto Bytes() const -> std::size_t { return bytes_; }
    [[nodiscard]] auto ResourceId() const -> std::uint64_t { return resource_id_; }
    [[nodiscard]] auto Empty() const -> bool { return resource_id_ == 0; }
    [[nodiscard]] auto TrySetExtent(std::uint32_t width, std::uint32_t height) -> bool {
      if (static_cast<std::size_t>(width) * height *
              TextureFormatBytesPerPixel(TextureFormat::Rgba32f) >
          bytes_) {
        return false;
      }
      width_  = width;
      height_ = height;
      return true;
    }

   private:
    std::uint32_t width_       = 0;
    std::uint32_t height_      = 0;
    std::uint64_t resource_id_ = 0;
    std::size_t   bytes_       = 0;
  };

  std::uint64_t create_count = 0;
  std::uint64_t next_id      = 1;

  auto CreateSceneWorkImage(std::uint32_t width, std::uint32_t height) -> SceneWorkImage {
    ++create_count;
    return SceneWorkImage{width, height, next_id++};
  }
};

using Pair = SceneWorkImagePool<HostSceneWorkBackend>;

TEST(SceneWorkImagePool, TheFirstAccessCreatesAMember) {
  HostSceneWorkBackend backend;
  Pair                 pair;
  pair.Ensure(backend, ImageExtent{16, 9});
  EXPECT_EQ(backend.create_count, 0U);
  EXPECT_EQ(pair.CurrentBytes(), 0U);

  auto& first = pair.Member(SceneWorkMember::Member0);
  EXPECT_EQ(backend.create_count, 1U);
  EXPECT_EQ(pair.MemberCount(), 1U);
  EXPECT_EQ(pair.CurrentBytes(), 16U * 9 * 16);
  EXPECT_EQ(first.Width(), 16U);
  EXPECT_EQ(first.Height(), 9U);
  EXPECT_EQ(first.Format(), TextureFormat::Rgba32f);

  auto& second = pair.Member(SceneWorkMember::Member1);
  EXPECT_EQ(pair.MemberCount(), 2U);
  EXPECT_NE(first.ResourceId(), second.ResourceId());
  EXPECT_EQ(&pair.Member(SceneWorkMember::Member0), &first);
  EXPECT_EQ(backend.create_count, 2U);
}

TEST(SceneWorkImagePool, AccessWithoutAnExtentThrows) {
  HostSceneWorkBackend backend;
  Pair                 pair;
  EXPECT_THROW((void)pair.Member(SceneWorkMember::Member0), std::runtime_error);
  EXPECT_THROW(pair.Ensure(backend, ImageExtent{0, 4}), std::runtime_error);
}

// The frames of a drag and the settled frame after it take turns: the second turn creates nothing.
TEST(SceneWorkImagePool, AlternatingExtentsKeepTheMemoryOfTheLargerOne) {
  HostSceneWorkBackend backend;
  Pair                 pair;
  const ImageExtent    drag{8, 8};
  const ImageExtent    settled{16, 16};
  pair.Ensure(backend, drag);
  const auto small_id = pair.Member(SceneWorkMember::Member0).ResourceId();
  pair.Ensure(backend, settled);
  const auto large_id = pair.Member(SceneWorkMember::Member0).ResourceId();
  EXPECT_NE(large_id, small_id);
  EXPECT_EQ(backend.create_count, 2U);
  EXPECT_EQ(pair.CurrentBytes(), 16U * 16 * 16);

  for (const auto extent : {drag, settled, drag, ImageExtent{4, 32}}) {
    pair.Ensure(backend, extent);
    auto& member = pair.Member(SceneWorkMember::Member0);
    EXPECT_EQ(member.ResourceId(), large_id);
    EXPECT_EQ(member.Width(), extent.width);
    EXPECT_EQ(member.Height(), extent.height);
  }
  EXPECT_EQ(backend.create_count, 2U);
  EXPECT_EQ(pair.AllocationCount(), 2U);
}

TEST(SceneWorkImagePool, ReleaseDropsTheBytesAndKeepsTheCounts) {
  HostSceneWorkBackend backend;
  Pair                 pair;
  const ImageExtent    extent{32, 16};
  pair.Ensure(backend, extent);
  (void)pair.Member(SceneWorkMember::Member0);
  (void)pair.Member(SceneWorkMember::Member1);
  EXPECT_EQ(pair.CurrentBytes(), static_cast<std::size_t>(32) * 16 * 16 * 2);
  pair.Release();
  EXPECT_EQ(pair.CurrentBytes(), 0U);
  EXPECT_EQ(pair.PeakBytes(), static_cast<std::size_t>(32) * 16 * 16 * 2);
  EXPECT_EQ(pair.AllocationCount(), 2U);
  EXPECT_EQ(pair.MemberCount(), 0U);
}

// #1615: a stage gives one member back for a time. No pass can use the member until the next
// Ensure; the other member stays.
TEST(SceneWorkImagePool, AMemberThatWasGivenBackComesAgainAfterEnsure) {
  HostSceneWorkBackend backend;
  Pair                 pair;
  const ImageExtent    extent{16, 8};
  pair.Ensure(backend, extent);
  const auto kept_id  = pair.Member(SceneWorkMember::Member0).ResourceId();
  const auto first_id = pair.Member(SceneWorkMember::Member1).ResourceId();

  pair.ReleaseMember(SceneWorkMember::Member1);
  EXPECT_TRUE(pair.Allocated());
  EXPECT_EQ(pair.MemberCount(), 1U);
  EXPECT_EQ(pair.CurrentBytes(), extent.width * extent.height * 16U);
  EXPECT_THROW((void)pair.Member(SceneWorkMember::Member1), std::runtime_error);
  // A second release of the member changes nothing.
  pair.ReleaseMember(SceneWorkMember::Member1);
  EXPECT_EQ(pair.CurrentBytes(), extent.width * extent.height * 16U);

  pair.Ensure(backend, extent);
  EXPECT_NE(pair.Member(SceneWorkMember::Member1).ResourceId(), first_id);
  EXPECT_EQ(pair.Member(SceneWorkMember::Member0).ResourceId(), kept_id);
  EXPECT_EQ(backend.create_count, 3U);
}

TEST(SceneWorkImagePool, PreparingOneDestinationKeepsOtherRetiredSlotsInaccessible) {
  HostSceneWorkBackend backend;
  Pair                 pool;
  pool.Ensure(backend, {16, 8});
  const auto a = SceneWorkMember{0}, b = SceneWorkMember{1}, c = SceneWorkMember{2};
  const auto prior = pool.Member(a).ResourceId();
  const auto live  = pool.Member(b).ResourceId();
  (void)pool.Member(c);
  pool.ReleaseExcept({false, true, false});
  pool.PrepareWrite(a);
  EXPECT_EQ(pool.Capacity(a), 0U);
  EXPECT_EQ(pool.MemberCount(), 1U);
  EXPECT_EQ(pool.Member(b).ResourceId(), live);
  EXPECT_NE(pool.Member(a).ResourceId(), prior);
  EXPECT_THROW((void)pool.Member(c), std::runtime_error);
  EXPECT_EQ(pool.MemberCount(), 2U);
}

TEST(FrameSceneBinding, LaterSlotsKeepTheirIdentityAndEarlierAddresses) {
  HostSceneWorkBackend backend;
  Pair                 pool;
  pool.Ensure(backend, {16, 8});
  auto&      first = pool.Member(SceneWorkMember::Member0);
  const auto third = FrameSceneBinding::WorkImage(SceneWorkMember{2});
  EXPECT_NE(third, FrameSceneBinding::WorkImage(SceneWorkMember::Member1));
  EXPECT_NE(pool.Member(third.member).ResourceId(), first.ResourceId());
  EXPECT_EQ(&first, &pool.Member(SceneWorkMember::Member0));
  EXPECT_EQ(pool.MemberCount(), 2U);
  pool.Trim(1);
  EXPECT_EQ(pool.MemberCount(), 1U);
  EXPECT_EQ(pool.CurrentBytes(), 16U * 8 * 16);
}

}  // namespace
}  // namespace altraw
