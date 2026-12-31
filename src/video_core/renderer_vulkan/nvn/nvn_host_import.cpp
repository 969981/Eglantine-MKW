// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#ifdef __linux__
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(__linux__) && __has_include(<linux/udmabuf.h>)
#include <linux/udmabuf.h>
#define NVN_HAS_UDMABUF 1
#endif

#include <fmt/format.h>

#include "common/host_memory.h"
#include "common/memory_detect.h"
#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vma.h"

namespace Vulkan::Nvn {

ImportedHostPin::ImportedHostPin(Common::HostMemory& backing, const void* address, u64 length)
    : memory{backing.PinHostRange(address, length) ? &backing : nullptr}, host{address},
      size{length} {}

ImportedHostPin::ImportedHostPin(ImportedHostPin&& other) noexcept
    : memory{std::exchange(other.memory, nullptr)}, host{other.host}, size{other.size} {}

ImportedHostPin::~ImportedHostPin() {
    if (memory) {
        memory->UnpinHostRange(host, size);
    }
}

namespace {

void TouchPages(const u8* ptr, VkDeviceSize size) {
    constexpr VkDeviceSize PageSize = 4096;
    const auto touch = [](const u8* begin, const u8* end) {
        for (const u8* page = begin; page < end; page += PageSize) {
            static_cast<void>(*reinterpret_cast<const volatile u8*>(page));
        }
    };
#ifdef _WIN32
    const u8* const end = ptr + size;
    for (const u8* cursor = ptr; cursor < end;) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(cursor, &region, sizeof(region)) == 0) {
            return;
        }
        const u8* const region_end =
            (std::min)(static_cast<const u8*>(region.BaseAddress) + region.RegionSize, end);
        constexpr DWORD Readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                   PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                   PAGE_EXECUTE_WRITECOPY;
        if (region.State == MEM_COMMIT && (region.Protect & Readable) != 0 &&
            (region.Protect & PAGE_GUARD) == 0) {
            touch(cursor, region_end);
        }
        cursor = region_end;
    }
#else
    touch(ptr, ptr + size);
#endif
}

}

void HostImporter::MakeResident(const u8* ptr, VkDeviceSize size) {
    constexpr VkDeviceSize ParallelSize = VkDeviceSize{64} << 20;
    constexpr VkDeviceSize PartAlignment = VkDeviceSize{1} << 20;
    if (size < ParallelSize) {
        TouchPages(ptr, size);
        return;
    }
    std::array<std::thread, 3> helpers;
    const VkDeviceSize part = size / (helpers.size() + 1) / PartAlignment * PartAlignment;
    VkDeviceSize offset = 0;
    for (std::thread& helper : helpers) {
        try {
            helper = std::thread(TouchPages, ptr + offset, part);
        } catch (const std::system_error&) {
            break;
        }
        offset += part;
    }
    TouchPages(ptr + offset, size - offset);
    for (std::thread& helper : helpers) {
        if (helper.joinable()) {
            helper.join();
        }
    }
}

HostImporter::PhysicalMemory HostImporter::QueryPhysicalMemory() noexcept {
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) {
        return {};
    }
    return {.total = status.ullTotalPhys, .available = status.ullAvailPhys};
#elif defined(__linux__)
    const long page = sysconf(_SC_PAGESIZE);
    const long total = sysconf(_SC_PHYS_PAGES);
    const long available = sysconf(_SC_AVPHYS_PAGES);
    if (page <= 0 || total <= 0 || available <= 0) {
        return {};
    }
    return {.total = static_cast<u64>(total) * static_cast<u64>(page),
            .available = static_cast<u64>(available) * static_cast<u64>(page)};
#else
    return {};
#endif
}

class HostImporter::Source {
public:
    Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    ~Source() {
        CloseDmaBuf();
    }

    void SetHostPointer(void* ptr, u32 type_bits) noexcept {
        CloseDmaBuf();
        host = ptr;
        memory_type_bits = type_bits;
    }

    void SetDmaBuf(int fd) noexcept {
        CloseDmaBuf();
        dma_buf = fd;
    }

    void SetMemoryTypes(u32 type_bits) noexcept {
        memory_type_bits = type_bits;
    }

    void ReleaseDmaBufToDriver() noexcept {
        dma_buf = -1;
    }

    [[nodiscard]] void* Host() const noexcept {
        return host;
    }

    [[nodiscard]] int DmaBuf() const noexcept {
        return dma_buf;
    }

    [[nodiscard]] u32 MemoryTypeBits() const noexcept {
        return memory_type_bits;
    }

    [[nodiscard]] VkExternalMemoryHandleTypeFlagBits HandleType() const noexcept {
        return host != nullptr ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
                               : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    }

private:
    void CloseDmaBuf() noexcept {
#ifdef __linux__
        if (dma_buf >= 0) {
            close(dma_buf);
        }
#endif
        dma_buf = -1;
    }

    void* host{};
    int dma_buf{-1};
    u32 memory_type_bits{};
};

HostImporter::HostImporter(const Device& device_, VmaAllocator allocator_)
    : device{device_}, allocator{allocator_} {
    if (!device.IsExtExternalMemoryHostSupported()) {
        return;
    }
    const auto& dld = device.GetDispatchLoader();
    get_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
        dld.vkGetDeviceProcAddr(*device.GetLogical(), "vkGetMemoryHostPointerPropertiesEXT"));
    if (!get_properties) {
        return;
    }
    if (device.IsDmaBufImportSupported()) {
        get_fd_properties = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            dld.vkGetDeviceProcAddr(*device.GetLogical(), "vkGetMemoryFdPropertiesKHR"));
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_properties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        .pNext = nullptr,
        .minImportedHostPointerAlignment = 0,
    };
    VkPhysicalDeviceProperties2 properties2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host_properties,
        .properties = {},
    };
    device.GetPhysical().GetProperties2(properties2);
    min_alignment = host_properties.minImportedHostPointerAlignment;
    if (min_alignment == 0 || !std::has_single_bit(min_alignment)) {
        get_properties = nullptr;
        min_alignment = 0;
    }
}

bool HostImporter::IsAligned(const void* ptr, u64 size) const noexcept {
    if (!Available() || size == 0) {
        return false;
    }
    return reinterpret_cast<uintptr_t>(ptr) % min_alignment == 0 && size % min_alignment == 0;
}

VkResult HostImporter::OpenHostPointer(void* ptr, Source& out, std::string& error) const {
    VkMemoryHostPointerPropertiesEXT pointer_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    const VkResult result =
        get_properties(*device.GetLogical(), VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                       ptr, &pointer_properties);
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryHostPointerPropertiesEXT failed";
        return result;
    }
    out.SetHostPointer(ptr, pointer_properties.memoryTypeBits);
    return VK_SUCCESS;
}

VkResult HostImporter::OpenDmaBuf([[maybe_unused]] int file, [[maybe_unused]] u64 offset,
                                  [[maybe_unused]] VkDeviceSize size, [[maybe_unused]] Source& out,
                                  std::string& error) const {
#ifdef NVN_HAS_UDMABUF
    if (!get_fd_properties) {
        error = "the driver has no dma-buf import";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    static const int udmabuf = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (udmabuf < 0) {
        error = "/dev/udmabuf cannot be opened";
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const udmabuf_create request{
        .memfd = static_cast<u32>(file),
        .flags = UDMABUF_FLAGS_CLOEXEC,
        .offset = offset,
        .size = size,
    };
    const int dma_buf = ioctl(udmabuf, UDMABUF_CREATE, &request);
    if (dma_buf < 0) {
        error = fmt::format("UDMABUF_CREATE of {:#x} bytes failed: {}", size,
                            std::generic_category().message(errno));
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    out.SetDmaBuf(dma_buf);
    VkMemoryFdPropertiesKHR fd_properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    const VkResult result =
        get_fd_properties(*device.GetLogical(), VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                          dma_buf, &fd_properties);
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryFdPropertiesKHR failed";
        return result;
    }
    out.SetMemoryTypes(fd_properties.memoryTypeBits);
    return VK_SUCCESS;
#else
    error = "built without udmabuf";
    return VK_ERROR_FEATURE_NOT_PRESENT;
#endif
}

VkResult HostImporter::OpenSource(void* ptr, VkDeviceSize size, Source& out, std::string& error,
                                  u64* resident_ns) const {
    if (ImportsDmaBufs()) {
        const Common::HostMemory* const memory = guest_backing.load(std::memory_order_acquire);
        const auto range = memory != nullptr ? memory->FindBackingFileRange(ptr, size)
                                             : std::nullopt;
        if (!range) {
            error = "the range is not guest memory";
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        return OpenDmaBuf(range->fd, range->offset, size, out, error);
    }
    const auto begin = std::chrono::steady_clock::now();
    MakeResident(static_cast<const u8*>(ptr), size);
    if (resident_ns != nullptr) {
        *resident_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - begin)
                                            .count());
    }
    return OpenHostPointer(ptr, out, error);
}

u32 HostImporter::SelectMemoryType(const Source& source, u32 candidates) const {
    const auto memory_properties = device.GetPhysical().GetMemoryProperties().memoryProperties;
    constexpr VkMemoryPropertyFlags Coherent =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const auto find = [&](VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags refused) {
        for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((candidates & (1u << i)) != 0 && (flags & wanted) == wanted &&
                (flags & refused) == 0) {
                return i;
            }
        }
        return ~0u;
    };
    if (source.HandleType() == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        const u32 cached = find(Coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (cached != ~0u) {
            return cached;
        }
    }
    return find(Coherent, 0);
}

VkResult HostImporter::CreateExternalBuffer(VkExternalMemoryHandleTypeFlagBits handle_type,
                                            VkDeviceSize size, VkBufferUsageFlags usage,
                                            vk::Buffer& out) const {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    const VkExternalMemoryBufferCreateInfo external_info{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(handle_type),
    };
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_buffer{};
    const VkResult result = dld.vkCreateBuffer(logical, &buffer_ci, nullptr, &raw_buffer);
    if (result == VK_SUCCESS) {
        out = vk::Buffer{raw_buffer, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};
    }
    return result;
}

VkResult HostImporter::AllocateSource(Source& source, VkDeviceSize size, VkBufferUsageFlags usage,
                                      u32 type_index, vk::DeviceMemory& out) const {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    const VkMemoryAllocateFlagsInfo address_flags{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = nullptr,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        .deviceMask = 0,
    };
    const void* const next =
        (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0 ? &address_flags : nullptr;
    const VkImportMemoryHostPointerInfoEXT host_import{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = next,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = source.Host(),
    };
    const VkImportMemoryFdInfoKHR fd_import{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = next,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = source.DmaBuf(),
    };
    const bool from_dma_buf =
        source.HandleType() == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = from_dma_buf ? static_cast<const void*>(&fd_import)
                              : static_cast<const void*>(&host_import),
        .allocationSize = size,
        .memoryTypeIndex = type_index,
    };
    VkDeviceMemory raw_memory{};
    const VkResult result = dld.vkAllocateMemory(logical, &allocate_info, nullptr, &raw_memory);
    if (result == VK_SUCCESS) {
        source.ReleaseDmaBufToDriver();
        out = vk::DeviceMemory{raw_memory, logical, dld};
    }
    return result;
}

VkResult HostImporter::Import(void* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                              ImportedBuffer& out, std::string& error) const {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("pointer {:p} / size {:#x} not aligned to {:#x}",
                            static_cast<const void*>(ptr), size, min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    u64 window_offset = 0;
    if (auto window = AcquireGuestWindow(ptr, size, usage, window_offset)) {
        vk::Buffer buffer;
        if (BindInWindow(*window, window_offset, size, usage, buffer) == VK_SUCCESS) {
            out.window = std::move(window);
            out.buffer = std::move(buffer);
            out.size = size;
            return VK_SUCCESS;
        }
    }
    Source source;
    const VkResult result = OpenSource(ptr, size, source, error);
    return result == VK_SUCCESS ? ImportSource(source, size, usage, out, error) : result;
}

void HostImporter::SetGuestBacking(Common::HostMemory* memory, bool share_windows) {
    std::scoped_lock lock{guest_windows_mutex};
    guest_windows.clear();
    guest_backing.store(memory, std::memory_order_release);
    share_guest_windows.store(share_windows, std::memory_order_release);
}

std::shared_ptr<const SharedGuestWindow> HostImporter::AcquireGuestWindow(
    const void* ptr, VkDeviceSize size, VkBufferUsageFlags usage, u64& offset) const {
    if (!ImportsDmaBufs() || !share_guest_windows.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::scoped_lock lock{guest_windows_mutex};
    Common::HostMemory* const memory = guest_backing.load(std::memory_order_acquire);
    const auto range = memory != nullptr ? memory->FindBackingFileRange(ptr, size) : std::nullopt;
    if (!range) {
        return nullptr;
    }
    std::erase_if(guest_windows, [](const auto& window) { return window.expired(); });
    for (const auto& candidate : guest_windows) {
        auto window = candidate.lock();
        if (window && range->offset >= window->offset &&
            range->offset - window->offset <= window->size &&
            size <= window->size - (range->offset - window->offset)) {
            offset = range->offset - window->offset;
            return window;
        }
    }
    const u64 low = range->offset & ~(GuestWindowSize - 1);
    const u64 high =
        (std::min)((range->offset + size + GuestWindowSize - 1) & ~(GuestWindowSize - 1),
                   static_cast<u64>(memory->BackingSize()) & ~(min_alignment - 1));
    if (high < range->offset + size ||
        Common::GetAvailablePhysicalMemory() <
            QueryPhysicalMemory().total / 4 + (high - low)) {
        return nullptr;
    }
    auto window = std::make_shared<SharedGuestWindow>();
    window->pin.emplace(*memory, memory->BackingBasePointer() + low, high - low);
    window->offset = low;
    window->size = high - low;
    Source source;
    std::string error;
    vk::Buffer probe;
    if (OpenDmaBuf(range->fd, low, window->size, source, error) != VK_SUCCESS ||
        CreateExternalBuffer(source.HandleType(), min_alignment, usage, probe) != VK_SUCCESS) {
        return nullptr;
    }
    window->memory_type_bits =
        device.GetLogical().GetBufferMemoryRequirements(*probe).memoryTypeBits &
        source.MemoryTypeBits();
    window->type_index = SelectMemoryType(source, window->memory_type_bits);
    if (window->type_index == ~0u ||
        AllocateSource(source, window->size, usage, window->type_index, window->memory) !=
            VK_SUCCESS) {
        return nullptr;
    }
    guest_windows.push_back(window);
    guest_windows_imported.fetch_add(1, std::memory_order_relaxed);
    offset = range->offset - low;
    return window;
}

VkResult HostImporter::BindInWindow(const SharedGuestWindow& window, u64 offset, VkDeviceSize size,
                                    VkBufferUsageFlags usage, vk::Buffer& out) const {
    vk::Buffer buffer;
    const VkResult created = CreateExternalBuffer(
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, size, usage, buffer);
    if (created != VK_SUCCESS) {
        return created;
    }
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(*buffer);
    if ((requirements.memoryTypeBits & (1u << window.type_index)) == 0 ||
        offset > window.size || requirements.size > window.size - offset ||
        (requirements.alignment != 0 && offset % requirements.alignment != 0)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult bound = device.GetDispatchLoader().vkBindBufferMemory(
        *device.GetLogical(), *buffer, *window.memory, offset);
    if (bound == VK_SUCCESS) {
        out = std::move(buffer);
    }
    return bound;
}

VkResult HostImporter::ImportSource(Source& source, VkDeviceSize size, VkBufferUsageFlags usage,
                                    ImportedBuffer& out, std::string& error) const {
    vk::Buffer buffer;
    VkResult result = CreateExternalBuffer(source.HandleType(), size, usage, buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(*buffer);
    const u32 type_index =
        SelectMemoryType(source, requirements.memoryTypeBits & source.MemoryTypeBits());
    if (type_index == ~0u) {
        error = fmt::format("no host-coherent memory type (import types {:#x}, buffer types "
                            "{:#x})",
                            source.MemoryTypeBits(), requirements.memoryTypeBits);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (requirements.size > size) {
        error = fmt::format("buffer needs {:#x} bytes, only {:#x} imported", requirements.size,
                            size);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    vk::DeviceMemory memory;
    result = AllocateSource(source, size, usage, type_index, memory);
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (import) failed";
        return result;
    }
    result = device.GetDispatchLoader().vkBindBufferMemory(*device.GetLogical(), *buffer, *memory,
                                                           0);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory failed";
        return result;
    }
    out.buffer = std::move(buffer);
    out.memory = std::move(memory);
    out.size = size;
    return VK_SUCCESS;
}

VkResult HostImporter::ImportChunk(u8* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                                   ImportedChunk& out, std::string& error,
                                   ImportTiming* timing) const {
    using Clock = std::chrono::steady_clock;
    const auto ns_since = [](Clock::time_point begin) {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
    };
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("chunk {:p} / size {:#x} not aligned to {:#x}",
                            static_cast<const void*>(ptr), size, min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto begin = Clock::now();
    u64 window_offset = 0;
    if (auto window = AcquireGuestWindow(ptr, size, usage, window_offset)) {
        if (timing) {
            timing->alloc_ns = ns_since(begin);
        }
        out.host = ptr;
        out.size = size;
        out.memory_type_bits = window->memory_type_bits;
        out.type_index = window->type_index;
        out.handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        out.window_offset = window_offset;
        out.window = std::move(window);
        return VK_SUCCESS;
    }
    u64 resident_ns = 0;
    Source source;
    VkResult result = OpenSource(ptr, size, source, error, &resident_ns);
    if (timing) {
        timing->resident_ns = resident_ns;
        timing->props_ns = ns_since(begin) - resident_ns;
    }
    if (result != VK_SUCCESS) {
        return result;
    }
    vk::Buffer probe;
    result = CreateExternalBuffer(source.HandleType(), min_alignment, usage, probe);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer (probe) failed";
        return result;
    }
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(*probe);
    const u32 candidates = requirements.memoryTypeBits & source.MemoryTypeBits();
    const u32 type_index = SelectMemoryType(source, candidates);
    if (type_index == ~0u) {
        error = "no host-coherent memory type for the imported chunk";
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const VkExternalMemoryHandleTypeFlagBits handle_type = source.HandleType();
    begin = Clock::now();
    result = AllocateSource(source, size, usage, type_index, out.memory);
    if (timing) {
        timing->alloc_ns = ns_since(begin);
    }
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (chunk import) failed";
        return result;
    }
    out.host = ptr;
    out.size = size;
    out.memory_type_bits = candidates;
    out.type_index = type_index;
    out.handle_type = handle_type;
    return VK_SUCCESS;
}

VkResult HostImporter::CreateBufferInChunk(const ImportedChunk& chunk, VkDeviceSize offset,
                                           VkDeviceSize size, VkBufferUsageFlags usage,
                                           vk::Buffer& out, std::string& error) const {
    vk::Buffer buffer;
    VkResult result = CreateExternalBuffer(chunk.handle_type, size, usage, buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(*buffer);
    if (!(requirements.memoryTypeBits & (1u << chunk.type_index)) || offset >= chunk.size ||
        (std::max)(size, requirements.size) > chunk.size - offset ||
        (requirements.alignment != 0 &&
         (chunk.window_offset + offset) % requirements.alignment != 0)) {
        error = fmt::format("pool at chunk offset {:#x} (+{:#x}) does not fit the chunk's memory "
                            "type/alignment {:#x}",
                            offset, size, requirements.alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    result = device.GetDispatchLoader().vkBindBufferMemory(*device.GetLogical(), *buffer,
                                                           chunk.window ? *chunk.window->memory
                                                                        : *chunk.memory,
                                                           chunk.window_offset + offset);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory (chunk) failed";
        return result;
    }
    out = std::move(buffer);
    return VK_SUCCESS;
}

bool HostImporter::ProbeSharedMapping(VkBufferUsageFlags usage, std::string& error,
                                      VkResult& out_result) {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        out_result = VK_ERROR_EXTENSION_NOT_PRESENT;
        return false;
    }
#if defined(__linux__) && defined(__NR_memfd_create)
#ifndef MFD_CLOEXEC
    constexpr unsigned int MFD_CLOEXEC = 0x0001U;
#endif
#ifndef MFD_ALLOW_SEALING
    constexpr unsigned int MFD_ALLOW_SEALING = 0x0002U;
#endif
    const VkDeviceSize size = min_alignment;
    const long raw_fd = syscall(__NR_memfd_create, "nvn-import-probe",
                                MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (raw_fd < 0) {
        out_result = VK_SUCCESS;
        return true;
    }
    const int fd = static_cast<int>(raw_fd);
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    void* const ptr = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    static_cast<volatile u8*>(ptr)[0] = 0;
    import_dma_bufs.store(false, std::memory_order_release);
    VkResult result;
    {
        ImportedBuffer probe_buf;
        result = Import(ptr, size, usage, probe_buf, error);
    }
#if defined(F_ADD_SEALS) && defined(F_SEAL_SHRINK)
    const Common::HostMemory* const memory = guest_backing.load(std::memory_order_acquire);
    if (result == VK_ERROR_INVALID_EXTERNAL_HANDLE_KHR && get_fd_properties != nullptr &&
        memory != nullptr && memory->FindBackingFileRange(memory->BackingBasePointer(), size) &&
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0) {
        std::string dma_buf_error;
        ImportedBuffer probe_buf;
        Source source;
        VkResult dma_buf_result = OpenDmaBuf(fd, 0, size, source, dma_buf_error);
        if (dma_buf_result == VK_SUCCESS) {
            dma_buf_result = ImportSource(source, size, usage, probe_buf, dma_buf_error);
        }
        if (dma_buf_result == VK_SUCCESS) {
            result = VK_SUCCESS;
            error.clear();
            import_dma_bufs.store(true, std::memory_order_release);
        } else {
            error += fmt::format("; dma-buf: {}", dma_buf_error);
        }
    }
#endif
    munmap(ptr, static_cast<size_t>(size));
    close(fd);
    out_result = result;
    return result == VK_SUCCESS;
#else
    error.clear();
    out_result = VK_SUCCESS;
    return true;
#endif
}

}
