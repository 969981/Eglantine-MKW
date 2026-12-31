// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/literals.h"
#include "common/scope_exit.h"
#include "common/switches.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw_resources.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_memory_policy.h"

namespace {

using namespace Common::Literals;
namespace Nvn = Vulkan::Nvn;
using Nvn::ImageCacheBudget;
using Nvn::MemoryFacts;
using Nvn::MemoryPolicy;

TEST_CASE("NVN limits guest page imports on Linux hosts with little physical memory",
          "[nvn][host-import-budget]") {
    const auto limit = MemoryPolicy::HostImportLimit;
    CHECK(limit(true, true, 16_GiB, 8188_MiB, false) == 512_MiB);
    CHECK(limit(true, true, 14_GiB, 7_GiB, false) == 512_MiB);
    CHECK(limit(true, true, 14_GiB - 1, 7_GiB, false) == 0);
    CHECK(limit(true, true, 8_GiB, 7_GiB, false) == 0);
    CHECK_FALSE(limit(false, true, 16_GiB, 8_GiB, false));
    CHECK_FALSE(limit(true, false, 16_GiB, 8_GiB, false));
    CHECK(limit(true, true, 0, 8_GiB, false) == 0);
    CHECK_FALSE(limit(true, true, 0, 8_GiB, true));
    CHECK_FALSE(limit(true, true, 16_GiB + 1, 8_GiB, false));
    CHECK_FALSE(limit(true, true, 16_GiB, 7_GiB - 1, false));
    CHECK_FALSE(limit(true, true, 16_GiB, 8_GiB, true));
}

TEST_CASE("NVN demand imports return unused capacity after failure and retirement",
          "[nvn][host-import-budget]") {
    auto budget = std::make_shared<Nvn::HostImportBudget>(192_MiB, 8);
    constexpr u64 base = 1_GiB;
    Nvn::HostImportReservation large;
    CHECK_FALSE(large.TryReserve(budget, base, 0, 2_GiB));
    CHECK_FALSE(large.TryReserve(budget, base, 128_MiB + 1, 2_GiB));
    CHECK_FALSE(large.TryReserve(budget, base, 128_MiB, 896_MiB - 1));
    REQUIRE(large.TryReserve(budget, base, 128_MiB, 896_MiB));
    CHECK_FALSE(large.TryReserve(budget, base, 1_MiB, 2_GiB));
    CHECK(budget->Remaining() == 64_MiB);
    CHECK_FALSE(budget->Overlaps(base - 1, 1));
    CHECK(budget->Overlaps(base - 1, 2));
    CHECK(budget->Overlaps(base, 1));
    CHECK_FALSE(budget->Overlaps(base + 128_MiB, 1));
    CHECK_FALSE(budget->Overlaps(base + 1, 0));
    {
        Nvn::HostImportReservation other;
        CHECK_FALSE(other.TryReserve(budget, base, 64_MiB + 1, 2_GiB));
        REQUIRE(other.TryReserve(budget, base, 64_MiB, 2_GiB));
        CHECK(budget->Remaining() == 0);
        large.Release();
        large.Release();
        CHECK(budget->Remaining() == 128_MiB);
        CHECK(budget->Overlaps(base, 4));
        CHECK_FALSE(budget->Overlaps(base + 64_MiB, 1));
        REQUIRE(large.TryReserve(budget, base, 64_MiB, 2_GiB));
        Nvn::HostImportReservation third;
        CHECK_FALSE(third.TryReserve(budget, base, 1_MiB, 2_GiB));
        CHECK(budget->Remaining() == 64_MiB);
    }
    CHECK(budget->Remaining() == 128_MiB);
    CHECK(budget->Overlaps(base, 4));
    large.Release();
    CHECK_FALSE(budget->Overlaps(base, 4));
    CHECK(budget->Remaining() == 192_MiB);
}

struct Card {
    const char* name;
    u64 heap;
    u64 budget;
    bool amd;
    bool unified;
};

struct Load {
    const char* name;
    u64 others;
    u64 images;
    u64 largest_pool;
    bool mario_kart;
};

constexpr std::array CARDS{
    Card{"4 GB NVIDIA", 4096_MiB, 3400_MiB, false, false},
    Card{"4 GB AMD", 4096_MiB, 3500_MiB, true, false},
    Card{"6 GB NVIDIA", 6144_MiB, 5300_MiB, false, false},
    Card{"6 GB AMD", 6128_MiB, 5500_MiB, true, false},
    Card{"8 GB NVIDIA", 8188_MiB, 7300_MiB, false, false},
    Card{"8 GB AMD", 8176_MiB, 7500_MiB, true, false},
    Card{"12 GB NVIDIA", 12282_MiB, 11242_MiB, false, false},
    Card{"12 GB AMD", 12272_MiB, 11400_MiB, true, false},
    Card{"16 GB NVIDIA", 16376_MiB, 15100_MiB, false, false},
    Card{"16 GB AMD", 16368_MiB, 15400_MiB, true, false},
    Card{"integrated", 16384_MiB, 2304_MiB, true, true},
};

constexpr std::array LOADS{
    Load{"Pokopia", 1852_MiB, 993_MiB, 3500_MiB, false},
    Load{"Tears of the Kingdom", 1752_MiB, 3946_MiB, 0, false},
    Load{"Fire Emblem", 2121_MiB, 3363_MiB, 0, false},
    Load{"Wonder", 1147_MiB, 600_MiB, 0, false},
    Load{"Mario Kart World", 4755_MiB, 3619_MiB, 0, true},
};

u64 OldImageCache(const Card& card, bool mario_kart) {
    const bool small = mario_kart && card.heap <= 8_GiB;
    const u64 percent = card.budget <= 6144_MiB ? 45 : 60;
    const u64 cap = small ? (card.amd ? 2816_MiB : 3072_MiB) : 4096_MiB;
    return (std::min)(card.budget * percent / 100, cap);
}

u64 OldReserve(const Card& card, bool mario_kart) {
    return mario_kart && card.amd && card.heap <= 8_GiB ? (std::min)(card.budget / 12, 512_MiB) : 0;
}

u64 OldSparsePages(const Card& card, bool mario_kart) {
    const u64 local = mario_kart ? (std::min)(card.heap, card.budget) : card.heap;
    return (std::clamp)(local / 5 * 2, u64{1_GiB}, u64{12_GiB});
}

MemoryFacts Facts(const Card& card, u64 others, u64 images) {
    return {card.heap, card.budget, others + images, images, card.unified};
}

void SetEnvironment(const char* name, const char* value) {
    Common::Switch::Set(name, *value == '\0' ? std::nullopt
                                             : std::optional<std::string_view>{value});
}

}

TEST_CASE("NVN memory policy keeps every earlier decision on cards with an ample budget",
          "[nvn][nvn-memory-policy]") {
    for (const Card& card : CARDS) {
        if (card.heap <= 8_GiB || card.unified) {
            continue;
        }
        INFO(card.name);
        for (u64 budget = 0; budget <= card.heap; budget += 256_MiB) {
            REQUIRE_FALSE(MemoryPolicy::Limited(card.heap, budget, false));
            REQUIRE_FALSE(MemoryPolicy::Limited(card.heap, budget, true));
            REQUIRE(MemoryPolicy::SparsePages(card.heap, budget, false) ==
                    (std::clamp)(card.heap / 5 * 2, u64{1_GiB}, u64{12_GiB}));
        }
        CHECK(MemoryPolicy::Reserve(card.budget, false) == 0);
        CHECK(MemoryPolicy::PoolMirrors(card.budget, 4096_MiB, false) == 4096_MiB);
        for (u64 used = 0; used <= card.budget + 2_GiB; used += 64_MiB) {
            const MemoryFacts facts = Facts(card, used, 0);
            REQUIRE(MemoryPolicy::ImageCache(facts, false) == OldImageCache(card, true));
            REQUIRE(MemoryPolicy::ImageCache(facts, false) == OldImageCache(card, false));
            REQUIRE_FALSE(MemoryPolicy::PoolInHostMemory(facts, 4_GiB, false));
            const auto before = Nvn::MeasureStoragePressure(card.budget, used, 300_MiB);
            const auto now = MemoryPolicy::Pressure(card.budget, used, 300_MiB, false);
            REQUIRE(before.excess == now.excess);
            REQUIRE(before.hard == now.hard);
        }
    }
}

TEST_CASE("NVN memory policy covers the small card rules of Mario Kart World for every game",
          "[nvn][nvn-memory-policy]") {
    std::string table = "\ncard | game | image cache MiB old/new | reserve old/new | mirrors "
                        "old/new | sparse pages old/new | largest pool old/new\n";
    for (const Card& card : CARDS) {
        const bool limited =
            MemoryPolicy::Limited(card.heap, card.budget, false, card.unified);
        for (const Load& load : LOADS) {
            INFO(card.name << ", " << load.name);
            const MemoryFacts facts = Facts(card, load.others, load.images);
            const u64 cache = MemoryPolicy::ImageCache(facts, limited);
            const u64 reserve = MemoryPolicy::Reserve(card.budget, limited);
            const u64 mirrors = MemoryPolicy::PoolMirrors(card.budget, 4096_MiB, limited);
            const MemoryFacts start = Facts(card, 476_MiB, 0);
            const bool host =
                load.largest_pool != 0 &&
                MemoryPolicy::PoolInHostMemory(start, load.largest_pool, limited);
            table += fmt::format(
                "{} | {} | {}/{} | {}/{} | 4096/{} | {}/{} | {}\n", card.name, load.name,
                OldImageCache(card, load.mario_kart) >> 20, cache >> 20,
                OldReserve(card, load.mario_kart) >> 20, reserve >> 20, mirrors >> 20,
                OldSparsePages(card, load.mario_kart) >> 20,
                MemoryPolicy::SparsePages(card.heap, card.budget, limited) >> 20,
                load.largest_pool == 0 ? "-" : host ? "video/system" : "video/video");
            CHECK(cache <= OldImageCache(card, false));
            if (load.mario_kart) {
                CHECK(cache <= OldImageCache(card, true));
                CHECK(reserve >= OldReserve(card, true));
            }
            if (load.others + 2816_MiB < MemoryPolicy::Usable(card.budget, limited)) {
                CHECK(load.others + cache <= MemoryPolicy::Usable(card.budget, limited));
            }
        }
    }
    WARN(table);
}

TEST_CASE("NVN memory policy does not thrash around its limits", "[nvn][nvn-memory-policy]") {
    bool limited = false;
    u32 changes = 0;
    for (u32 i = 0; i < 1000; ++i) {
        const u64 budget = i % 2 == 0 ? 8_GiB - 100_MiB : 8_GiB + 700_MiB;
        const bool next = MemoryPolicy::Limited(16_GiB, budget, limited, true);
        changes += next != limited;
        limited = next;
    }
    CHECK(changes == 1);
    CHECK_FALSE(MemoryPolicy::Limited(16_GiB, 9_GiB + 1, true, true));
    CHECK(MemoryPolicy::Limited(8_GiB, 8_GiB, false));
    CHECK(MemoryPolicy::Limited(8_GiB, 0, false));
    CHECK_FALSE(MemoryPolicy::Limited(12_GiB, 0, false));

    ImageCacheBudget budget;
    u64 current = budget.Next(6_GiB, 4_GiB, 0, true);
    CHECK(current == 4_GiB);
    CHECK(budget.Next(current, 4_GiB - 64_MiB, 1, true) == 4_GiB);
    CHECK(budget.Next(current, 3_GiB, 2, true) == 3_GiB);
    current = 3_GiB;
    for (u64 present = 3; present < 5000; ++present) {
        const u64 wanted = present % 100 == 0 ? 3_GiB : 4_GiB;
        const u64 next = budget.Next(current, wanted, present, true);
        REQUIRE(next == current);
    }
    CHECK(budget.Next(current, 3_GiB, 5000, true) == current);
    CHECK(budget.Next(current, 4_GiB, 5001, true) == current);
    CHECK(budget.Next(current, 4_GiB, 5600, true) == current);
    CHECK(budget.Next(current, 4_GiB, 5601, true) == 4_GiB);
}

TEST_CASE("NVN memory policy puts only large pools that do not fit in system memory",
          "[nvn][nvn-memory-policy]") {
    MemoryFacts facts{6_GiB, 5300_MiB, 476_MiB, 0, false};
    CHECK(MemoryPolicy::PoolInHostMemory(facts, 3500_MiB, true));
    CHECK_FALSE(MemoryPolicy::PoolInHostMemory(facts, 1_GiB, true));
    CHECK_FALSE(MemoryPolicy::PoolInHostMemory(facts, 3500_MiB, false));
    facts.occupied = 5300_MiB;
    CHECK_FALSE(MemoryPolicy::PoolInHostMemory(facts, 32_MiB, true));
    CHECK(MemoryPolicy::PoolInHostMemory(facts, 64_MiB, true));
    facts.unified = true;
    CHECK_FALSE(MemoryPolicy::PoolInHostMemory(facts, 3500_MiB, true));
}

TEST_CASE("NVN memory policy waits longer after each failed image", "[nvn][nvn-memory-policy]") {
    u64 present = 0;
    u32 failures = 0;
    for (const u64 delay : {1, 2, 4, 8, 16, 32, 64, 64, 64}) {
        CHECK(MemoryPolicy::RetryDelay(failures) == delay);
        present += MemoryPolicy::RetryDelay(failures++);
    }
    CHECK(present == 255);
    CHECK(MemoryPolicy::RetryDelay(~u32{0}) == 64);
}

TEST_CASE("NVN memory policy is not changed on a large card by a passing budget dip",
          "[nvn][nvn-memory-policy][vulkan]") {
    auto vulkan = NvnTest::MakeHeadlessVulkan();
    if (!vulkan || vulkan->device->GetMainHeapSize() <= 9_GiB || vulkan->device->IsIntegrated()) {
        SKIP("requires a discrete GPU with more than 9 GiB");
    }
    Nvn::Context::Impl impl(*vulkan->device, vulkan->submit_mutex, nullptr,
                            {.background_backing = false});
    impl.storage_cache_budget_auto = true;
    const auto pool_type = impl.CreatePoolMirrorBuffer(0x1000, 64_MiB).Location().memory_type;
    u64 present = 0;
    for (const u64 budget : {11242_MiB, 7300_MiB, 3000_MiB, 6100_MiB, 8800_MiB, 1024_MiB,
                             11242_MiB, 5000_MiB, 11242_MiB}) {
        INFO("budget MiB: " << (budget >> 20));
        for (u32 i = 0; i < 700; i += 2) {
            impl.stats.presents = present += 2;
            impl.UpdateMemoryPolicy({.budget = budget, .occupied = 6345_MiB});
            REQUIRE_FALSE(impl.LimitedVram());
            REQUIRE(impl.storage_cache_budget == 4096_MiB);
            REQUIRE(impl.pool_mirror_budget.load() == ~u64{0});
        }
        CHECK(impl.CreatePoolMirrorBuffer(0x1000, 64_MiB).Location().memory_type == pool_type);
    }

    impl.image_cache_budget = {};
    impl.UpdateMemoryPolicy({.budget = 5000_MiB, .occupied = 1000_MiB});
    CHECK(impl.storage_cache_budget == 2250_MiB);
    for (u32 i = 0; i < 700; i += 2) {
        impl.stats.presents = present += 2;
        impl.UpdateMemoryPolicy({.budget = 11242_MiB, .occupied = 1000_MiB});
    }
    CHECK(impl.storage_cache_budget == 4096_MiB);
}

TEST_CASE("NVN memory policy places pools and compressed images by a pretend budget",
          "[nvn][nvn-memory-policy][vulkan]") {
    if (Common::Switch::Find("EDEN_NX2_VRAM_LIMIT_MIB") != nullptr) {
        SKIP("EDEN_NX2_VRAM_LIMIT_MIB is already set");
    }
    SetEnvironment("EDEN_NX2_VRAM_LIMIT_MIB", "1024");
    SCOPE_EXIT {
        SetEnvironment("EDEN_NX2_VRAM_LIMIT_MIB", "");
    };
    auto vulkan = NvnTest::MakeHeadlessVulkan();
    if (!vulkan || vulkan->device->IsIntegrated() || !vulkan->device->IsOptimalBcnSupported() ||
        vulkan->device->GetDeviceMemoryBudget() == 0) {
        SKIP("requires a discrete GPU with BC textures and a memory budget");
    }
    Nvn::Context::Impl impl(*vulkan->device, vulkan->submit_mutex, nullptr,
                            {.background_backing = false});
    const auto memory = vulkan->device->GetDeviceMemoryPressure(impl.vma);
    CHECK(memory.budget <= 1200_MiB);
    impl.UpdateMemoryPolicy(memory);
    REQUIRE(impl.LimitedVram());

    const auto properties = vulkan->device->GetPhysical().GetMemoryProperties().memoryProperties;
    const auto device_local = [&](const Vulkan::vk::Buffer& buffer) {
        return (properties.memoryTypes[buffer.Location().memory_type].propertyFlags &
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    };
    const auto image_spills = [&] {
        return impl.spills.count[static_cast<size_t>(Vulkan::AllocationKind::StorageImage)].load();
    };
    const auto make_image = [&](VkFormat format, u32 levels) {
        return impl.allocator->CreateImage(
            VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = format,
                .extent = {1024, 1024, 1},
                .mipLevels = levels,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            },
            false, Vulkan::AllocationKind::StorageImage);
    };

    const auto small_pool = impl.CreatePoolMirrorBuffer(0x1000, 16_MiB);
    CHECK(device_local(small_pool));
    const auto large_pool = impl.CreatePoolMirrorBuffer(0x2000, 900_MiB);
    CHECK_FALSE(device_local(large_pool));

    const auto early = make_image(VK_FORMAT_BC7_UNORM_BLOCK, 11);
    CHECK(image_spills() == 0);
    std::vector<Vulkan::vk::Buffer> filler;
    for (u32 i = 0; i < 16; ++i) {
        const auto now = vulkan->device->GetDeviceMemoryPressure(impl.vma);
        if (now.occupied > now.budget / 100 * 80) {
            break;
        }
        filler.push_back(impl.CreateHostBuffer(64_MiB, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                               Vulkan::MemoryUsage::DeviceLocal,
                                               Vulkan::AllocationKind::Other));
    }
    const auto target = make_image(VK_FORMAT_R8G8B8A8_UNORM, 1);
    CHECK(image_spills() == 0);
    const auto late = make_image(VK_FORMAT_BC7_UNORM_BLOCK, 11);
    CHECK(image_spills() == 1);
    impl.allocator->SetLimitedMemory(false);
    const auto off = make_image(VK_FORMAT_BC7_UNORM_BLOCK, 11);
    CHECK(image_spills() == 1);
}

TEST_CASE("NVN shadow cache keeps separate scratch sizes within its free budget",
          "[nvn][nvn-memory-policy][nvn-shadow-reuse][vulkan]") {
    auto vulkan = NvnTest::MakeHeadlessVulkan();
    if (!vulkan) {
        SKIP("no Vulkan device");
    }
    Nvn::Context::Impl impl(*vulkan->device, vulkan->submit_mutex, nullptr,
                            {.background_backing = false});
    auto& resources = *impl.draw_resources;
    REQUIRE(resources.free_shadows.empty());
    impl.limited_vram = false;
    std::vector<std::shared_ptr<Nvn::ShadowChunk>> chunks;

    SECTION("best fit never consumes large scratch for a standard request") {
        auto bigger = resources.AcquireShadow(43_MiB + 256);
        auto smaller = resources.AcquireShadow(35_MiB + 256);
        REQUIRE(bigger);
        REQUIRE(smaller);
        bigger->used = bigger->size;
        smaller->used = smaller->size;
        const auto first = *bigger->buffer;
        const auto second = *smaller->buffer;
        chunks.push_back(std::move(bigger));
        chunks.push_back(std::move(smaller));
        resources.ReleaseShadows(chunks);
        REQUIRE(chunks.empty());
        REQUIRE(resources.free_shadows.size() == 2);
        auto standard = resources.AcquireShadow(8_MiB);
        REQUIRE(standard);
        CHECK(standard->size == 8_MiB);
        const auto allocations = resources.counters.shadow_chunks_created.load();
        auto a = resources.AcquireShadow(34_MiB);
        auto b = resources.AcquireShadow(43_MiB);
        REQUIRE(a);
        REQUIRE(b);
        CHECK(*a->buffer == second);
        CHECK(*b->buffer == first);
        CHECK(a->used == 0);
        CHECK(b->used == 0);
        CHECK(resources.counters.shadow_chunks_created.load() == allocations);
    }
    SECTION("a large host buffer is a temporary fallback during pressure") {
        auto host = std::make_shared<Nvn::ShadowChunk>();
        host->size = 33_MiB;
        host->buffer = impl.CreateHostBuffer(host->size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                             Vulkan::MemoryUsage::Download);
        const auto memory = vulkan->device->GetPhysical().GetMemoryProperties().memoryProperties;
        const u32 type = host->buffer.Location().memory_type;
        REQUIRE(type < memory.memoryTypeCount);
        if ((memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            SKIP("download memory is also device local");
        }
        const auto handle = *host->buffer;
        const std::weak_ptr<Nvn::ShadowChunk> watched = host;
        host->used = host->size;
        chunks.push_back(std::move(host));
        SECTION("without pressure it leaves the cache") {
            resources.ReleaseShadows(chunks);
            CHECK(watched.expired());
            CHECK(resources.free_shadows.empty());
            CHECK(resources.counters.shadow_chunks_destroyed.load() == 1);
        }
        SECTION("a matching request reuses it until pressure subsides") {
            resources.SetShadowPressure(true);
            resources.ReleaseShadows(chunks);
            REQUIRE_FALSE(watched.expired());
            auto small = resources.AcquireShadow(8_MiB);
            REQUIRE(small);
            CHECK(small->size == 8_MiB);
            const auto allocations = resources.counters.shadow_chunks_created.load();
            auto scratch = resources.AcquireShadow(33_MiB);
            REQUIRE(scratch);
            CHECK(*scratch->buffer == handle);
            CHECK(scratch->used == 0);
            CHECK(resources.counters.shadow_chunks_created.load() == allocations);
            chunks.push_back(std::move(scratch));
            resources.ReleaseShadows(chunks);
            resources.SetShadowPressure(false);
            CHECK(watched.expired());
            CHECK(resources.counters.shadow_chunks_destroyed.load() == 1);
        }
        SECTION("the fallback keeps only the largest fitting spill") {
            auto larger = std::make_shared<Nvn::ShadowChunk>();
            larger->size = 40_MiB;
            larger->buffer = impl.CreateHostBuffer(larger->size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                   Vulkan::MemoryUsage::Download);
            const auto second_type = larger->buffer.Location().memory_type;
            REQUIRE(second_type < memory.memoryTypeCount);
            const auto flags = memory.memoryTypes[second_type].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                SKIP("second download memory is device local");
            }
            const auto second = *larger->buffer;
            chunks.push_back(std::move(larger));
            resources.SetShadowPressure(true);
            resources.ReleaseShadows(chunks);
            CHECK(watched.expired());
            auto scratch = resources.AcquireShadow(33_MiB);
            REQUIRE(scratch);
            CHECK(*scratch->buffer == second);
            resources.SetShadowPressure(false);
            chunks.push_back(std::move(scratch));
            resources.ReleaseShadows(chunks);
            CHECK(resources.counters.shadow_chunks_destroyed.load() == 2);
        }
        SECTION("a larger device-local buffer takes priority") {
            auto local = resources.AcquireShadow(40_MiB);
            REQUIRE(local);
            const auto local_type = local->buffer.Location().memory_type;
            REQUIRE(local_type < memory.memoryTypeCount);
            const auto flags = memory.memoryTypes[local_type].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) {
                SKIP("no local buffer available");
            }
            const auto local_handle = *local->buffer;
            chunks.push_back(std::move(local));
            resources.SetShadowPressure(true);
            resources.ReleaseShadows(chunks);
            auto scratch = resources.AcquireShadow(33_MiB);
            REQUIRE(scratch);
            CHECK(*scratch->buffer == local_handle);
            resources.SetShadowPressure(false);
            CHECK(watched.expired());
        }
        SECTION("returning standard chunks can displace it within the byte limit") {
            resources.SetShadowPressure(true);
            resources.ReleaseShadows(chunks);
            REQUIRE_FALSE(watched.expired());
            for (u32 i = 0; i < 28; ++i) {
                auto standard = std::make_shared<Nvn::ShadowChunk>();
                standard->size = 8_MiB;
                chunks.push_back(std::move(standard));
            }
            resources.ReleaseShadows(chunks);
            CHECK(watched.expired());
            CHECK(resources.free_shadows.size() == 28);
            CHECK(resources.counters.shadow_chunks_destroyed.load() == 1);
        }
    }
    SECTION("returning standard chunks reclaim space from larger idle chunks") {
        const auto release = [&](u64 size, u32 count) {
            for (u32 i = 0; i < count; ++i) {
                auto chunk = std::make_shared<Nvn::ShadowChunk>();
                chunk->size = size;
                if (size > 32_MiB && size <= 64_MiB) {
                    chunk->buffer = impl.CreateHostBuffer(4_KiB, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                          Vulkan::MemoryUsage::DeviceLocal);
                }
                chunks.push_back(std::move(chunk));
            }
            resources.ReleaseShadows(chunks);
        };
        release(64_MiB + 256, 1);
        CHECK(resources.free_shadows.empty());
        release(64_MiB, 4);
        REQUIRE(resources.free_shadows.size() == 4);
        release(48_MiB, 1);
        CHECK(resources.free_shadows.size() == 4);
        release(8_MiB, 33);
        REQUIRE(resources.free_shadows.size() == 32);
        for (const auto& chunk : resources.free_shadows) {
            CHECK(chunk->size == 8_MiB);
        }
        CHECK(resources.counters.shadow_chunks_destroyed.load() == 7);
    }
    SECTION("limited devices retain their large scratch granularity") {
        impl.limited_vram = true;
        auto large = resources.AcquireShadow(33_MiB);
        REQUIRE(large);
        CHECK(large->size == 40_MiB);
        const auto buffer = *large->buffer;
        chunks.push_back(std::move(large));
        resources.ReleaseShadows(chunks);
        auto reused = resources.AcquireShadow(39_MiB);
        REQUIRE(reused);
        CHECK(*reused->buffer == buffer);
    }
}
