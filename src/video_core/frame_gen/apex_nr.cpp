// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from https://github.com/bit-twins/PengVIn

#include "video_core/frame_gen/apex_nr.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/logging.h"

namespace VideoCore::FrameGen::ApexNr {

#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))

#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef ARCH_SET_GS
#define ARCH_SET_GS 0x1001
#endif

extern "C" void apex_nr_vk_bridge();

__asm__(R"ASM(
.text
.globl apex_nr_vk_bridge
.type apex_nr_vk_bridge,@function
apex_nr_vk_bridge:
    push %rbp
    mov %rsp, %rbp
    sub $0xc0, %rsp
    mov %rdi, 0x00(%rsp)
    mov %rsi, 0x08(%rsp)
    movups %xmm6, 0x10(%rsp)
    movups %xmm7, 0x20(%rsp)
    movups %xmm8, 0x30(%rsp)
    movups %xmm9, 0x40(%rsp)
    movups %xmm10, 0x50(%rsp)
    movups %xmm11, 0x60(%rsp)
    movups %xmm12, 0x70(%rsp)
    movups %xmm13, 0x80(%rsp)
    movups %xmm14, 0x90(%rsp)
    movups %xmm15, 0xa0(%rsp)
    mov %r11, -0x10(%rbp)
    mov %rcx, %rdi
    mov %rdx, %rsi
    mov %r8, %rdx
    mov %r9, %rcx
    mov 0x30(%rbp), %r8
    mov 0x38(%rbp), %r9
    xor %eax, %eax
    cmp $6, %r10d
    jle 2f
    mov %r10d, %eax
    sub $6, %eax
    test $1, %al
    jz 1f
    sub $8, %rsp
1:
    mov %r10d, %eax
3:
    cmp $7, %eax
    jl 2f
    movslq %eax, %r11
    push 8(%rbp,%r11,8)
    dec %eax
    jmp 3b
2:
    mov -0x10(%rbp), %r11
    call *%r11
    lea -0xc0(%rbp), %rsp
    mov 0x00(%rsp), %rdi
    mov 0x08(%rsp), %rsi
    movups 0x10(%rsp), %xmm6
    movups 0x20(%rsp), %xmm7
    movups 0x30(%rsp), %xmm8
    movups 0x40(%rsp), %xmm9
    movups 0x50(%rsp), %xmm10
    movups 0x60(%rsp), %xmm11
    movups 0x70(%rsp), %xmm12
    movups 0x80(%rsp), %xmm13
    movups 0x90(%rsp), %xmm14
    movups 0xa0(%rsp), %xmm15
    mov %rbp, %rsp
    pop %rbp
    ret
)ASM");

extern "C" __attribute__((ms_abi)) u64 apex_nr_vk_get_instance_proc_addr(u64, const char*, u64, u64, u64, u64, u64, u64);
extern "C" __attribute__((ms_abi)) u64 apex_nr_vk_get_device_proc_addr(u64, const char*, u64, u64, u64, u64, u64, u64);

namespace {

constexpr u32 NGX_FEATURE_FRAME_GENERATION = 11;
constexpr u32 NGX_VERSION_API = 0x15;
constexpr u32 NGX_SUCCESS = 1;
constexpr u32 NGX_FAIL = 0xBAD00000;

bool NgxOk(u32 result) {
    return (result & 0xFFF00000U) != NGX_FAIL;
}

using VkInitFn = u32 (__attribute__((ms_abi)) *)(u64, const u16*, VkInstance, VkPhysicalDevice, VkDevice, void*, void*, u32, void*);
using VkPopulateFn = u32 (__attribute__((ms_abi)) *)(void*);
using VkCreateFeatureFn = u32 (__attribute__((ms_abi)) *)(VkDevice, VkCommandBuffer, s32, void*, void**);
using VkEvaluateFeatureFn = u32 (__attribute__((ms_abi)) *)(VkCommandBuffer, void*, void*, void*);
using VkReleaseFeatureFn = u32 (__attribute__((ms_abi)) *)(void*);
using VkShutdownFn = void (__attribute__((ms_abi)) *)(VkDevice);
using PfnNativeGipa = void* (*)(VkInstance, const char*);
using PfnNativeGdpa = void* (*)(VkDevice, const char*);

struct ArgCount {
    const char* name;
    int count;
};

static const ArgCount kArgCounts[] = {
    {"vkAcquireDrmDisplayEXT", 3},
    {"vkAcquireFullScreenExclusiveModeEXT", 2},
    {"vkAcquireImageANDROID", 5},
    {"vkAcquireImageOHOS", 5},
    {"vkAcquireNextImage2KHR", 3},
    {"vkAcquireNextImageKHR", 6},
    {"vkAcquirePerformanceConfigurationINTEL", 3},
    {"vkAcquireProfilingLockKHR", 2},
    {"vkAcquireWinrtDisplayNV", 2},
    {"vkAcquireXlibDisplayEXT", 3},
    {"vkAllocateCommandBuffers", 3},
    {"vkAllocateDescriptorSets", 3},
    {"vkAllocateMemory", 4},
    {"vkAntiLagUpdateAMD", 2},
    {"vkBeginCommandBuffer", 2},
    {"vkBindAccelerationStructureMemoryNV", 3},
    {"vkBindBufferMemory", 4},
    {"vkBindBufferMemory2", 3},
    {"vkBindBufferMemory2KHR", 3},
    {"vkBindDataGraphPipelineSessionMemoryARM", 3},
    {"vkBindImageMemory", 4},
    {"vkBindImageMemory2", 3},
    {"vkBindImageMemory2KHR", 3},
    {"vkBindOpticalFlowSessionImageNV", 5},
    {"vkBindTensorMemoryARM", 3},
    {"vkBindVideoSessionMemoryKHR", 4},
    {"vkBuildAccelerationStructuresKHR", 5},
    {"vkBuildMicromapsEXT", 4},
    {"vkClearShaderInstrumentationMetricsARM", 2},
    {"vkCmdBeginConditionalRendering2EXT", 2},
    {"vkCmdBeginConditionalRenderingEXT", 2},
    {"vkCmdBeginCustomResolveEXT", 2},
    {"vkCmdBeginDebugUtilsLabelEXT", 2},
    {"vkCmdBeginGpaSampleAMD", 4},
    {"vkCmdBeginGpaSessionAMD", 2},
    {"vkCmdBeginPerTileExecutionQCOM", 2},
    {"vkCmdBeginQuery", 4},
    {"vkCmdBeginQueryIndexedEXT", 5},
    {"vkCmdBeginRenderPass", 3},
    {"vkCmdBeginRenderPass2", 3},
    {"vkCmdBeginRenderPass2KHR", 3},
    {"vkCmdBeginRendering", 2},
    {"vkCmdBeginRenderingKHR", 2},
    {"vkCmdBeginShaderInstrumentationARM", 2},
    {"vkCmdBeginTransformFeedback2EXT", 4},
    {"vkCmdBeginTransformFeedbackEXT", 5},
    {"vkCmdBeginVideoCodingKHR", 2},
    {"vkCmdBindDescriptorBufferEmbeddedSamplers2EXT", 2},
    {"vkCmdBindDescriptorBufferEmbeddedSamplersEXT", 4},
    {"vkCmdBindDescriptorBuffersEXT", 3},
    {"vkCmdBindDescriptorSets", 8},
    {"vkCmdBindDescriptorSets2", 2},
    {"vkCmdBindDescriptorSets2KHR", 2},
    {"vkCmdBindIndexBuffer", 4},
    {"vkCmdBindIndexBuffer2", 5},
    {"vkCmdBindIndexBuffer2KHR", 5},
    {"vkCmdBindIndexBuffer3KHR", 2},
    {"vkCmdBindInvocationMaskHUAWEI", 3},
    {"vkCmdBindPipeline", 3},
    {"vkCmdBindPipelineShaderGroupNV", 4},
    {"vkCmdBindResourceHeapEXT", 2},
    {"vkCmdBindSamplerHeapEXT", 2},
    {"vkCmdBindShadersEXT", 4},
    {"vkCmdBindShadingRateImageNV", 3},
    {"vkCmdBindTileMemoryQCOM", 2},
    {"vkCmdBindTransformFeedbackBuffers2EXT", 4},
    {"vkCmdBindTransformFeedbackBuffersEXT", 6},
    {"vkCmdBindVertexBuffers", 5},
    {"vkCmdBindVertexBuffers2", 7},
    {"vkCmdBindVertexBuffers2EXT", 7},
    {"vkCmdBindVertexBuffers3KHR", 4},
    {"vkCmdBlitImage", 8},
    {"vkCmdBlitImage2", 2},
    {"vkCmdBlitImage2KHR", 2},
    {"vkCmdBuildAccelerationStructureNV", 9},
    {"vkCmdBuildAccelerationStructuresIndirectKHR", 6},
    {"vkCmdBuildAccelerationStructuresKHR", 4},
    {"vkCmdBuildClusterAccelerationStructureIndirectNV", 2},
    {"vkCmdBuildMicromapsEXT", 3},
    {"vkCmdBuildPartitionedAccelerationStructuresNV", 2},
    {"vkCmdClearAttachments", 5},
    {"vkCmdClearColorImage", 6},
    {"vkCmdClearDepthStencilImage", 6},
    {"vkCmdControlVideoCodingKHR", 2},
    {"vkCmdConvertCooperativeVectorMatrixNV", 3},
    {"vkCmdCopyAccelerationStructureKHR", 2},
    {"vkCmdCopyAccelerationStructureNV", 4},
    {"vkCmdCopyAccelerationStructureToMemoryKHR", 2},
    {"vkCmdCopyBuffer", 5},
    {"vkCmdCopyBuffer2", 2},
    {"vkCmdCopyBuffer2KHR", 2},
    {"vkCmdCopyBufferToImage", 6},
    {"vkCmdCopyBufferToImage2", 2},
    {"vkCmdCopyBufferToImage2KHR", 2},
    {"vkCmdCopyGpaSessionResultsAMD", 2},
    {"vkCmdCopyImage", 7},
    {"vkCmdCopyImage2", 2},
    {"vkCmdCopyImage2KHR", 2},
    {"vkCmdCopyImageToBuffer", 6},
    {"vkCmdCopyImageToBuffer2", 2},
    {"vkCmdCopyImageToBuffer2KHR", 2},
    {"vkCmdCopyImageToMemoryKHR", 2},
    {"vkCmdCopyMemoryIndirectKHR", 2},
    {"vkCmdCopyMemoryIndirectNV", 4},
    {"vkCmdCopyMemoryKHR", 2},
    {"vkCmdCopyMemoryToAccelerationStructureKHR", 2},
    {"vkCmdCopyMemoryToImageIndirectKHR", 2},
    {"vkCmdCopyMemoryToImageIndirectNV", 7},
    {"vkCmdCopyMemoryToImageKHR", 2},
    {"vkCmdCopyMemoryToMicromapEXT", 2},
    {"vkCmdCopyMicromapEXT", 2},
    {"vkCmdCopyMicromapToMemoryEXT", 2},
    {"vkCmdCopyQueryPoolResults", 8},
    {"vkCmdCopyQueryPoolResultsToMemoryKHR", 7},
    {"vkCmdCopyTensorARM", 2},
    {"vkCmdCuLaunchKernelNVX", 2},
    {"vkCmdCudaLaunchKernelNV", 2},
    {"vkCmdDebugMarkerBeginEXT", 2},
    {"vkCmdDebugMarkerEndEXT", 1},
    {"vkCmdDebugMarkerInsertEXT", 2},
    {"vkCmdDecodeVideoKHR", 2},
    {"vkCmdDecompressMemoryEXT", 2},
    {"vkCmdDecompressMemoryIndirectCountEXT", 6},
    {"vkCmdDecompressMemoryIndirectCountNV", 4},
    {"vkCmdDecompressMemoryNV", 3},
    {"vkCmdDispatch", 4},
    {"vkCmdDispatchBase", 7},
    {"vkCmdDispatchBaseKHR", 7},
    {"vkCmdDispatchDataGraphARM", 3},
    {"vkCmdDispatchGraphAMDX", 4},
    {"vkCmdDispatchGraphIndirectAMDX", 4},
    {"vkCmdDispatchGraphIndirectCountAMDX", 4},
    {"vkCmdDispatchIndirect", 3},
    {"vkCmdDispatchIndirect2KHR", 2},
    {"vkCmdDispatchTileQCOM", 2},
    {"vkCmdDraw", 5},
    {"vkCmdDrawClusterHUAWEI", 4},
    {"vkCmdDrawClusterIndirectHUAWEI", 3},
    {"vkCmdDrawIndexed", 6},
    {"vkCmdDrawIndexedIndirect", 5},
    {"vkCmdDrawIndexedIndirect2KHR", 2},
    {"vkCmdDrawIndexedIndirectCount", 7},
    {"vkCmdDrawIndexedIndirectCount2KHR", 2},
    {"vkCmdDrawIndexedIndirectCountAMD", 7},
    {"vkCmdDrawIndexedIndirectCountKHR", 7},
    {"vkCmdDrawIndirect", 5},
    {"vkCmdDrawIndirect2KHR", 2},
    {"vkCmdDrawIndirectByteCount2EXT", 6},
    {"vkCmdDrawIndirectByteCountEXT", 7},
    {"vkCmdDrawIndirectCount", 7},
    {"vkCmdDrawIndirectCount2KHR", 2},
    {"vkCmdDrawIndirectCountAMD", 7},
    {"vkCmdDrawIndirectCountKHR", 7},
    {"vkCmdDrawMeshTasksEXT", 4},
    {"vkCmdDrawMeshTasksIndirect2EXT", 2},
    {"vkCmdDrawMeshTasksIndirectCount2EXT", 2},
    {"vkCmdDrawMeshTasksIndirectCountEXT", 7},
    {"vkCmdDrawMeshTasksIndirectCountNV", 7},
    {"vkCmdDrawMeshTasksIndirectEXT", 5},
    {"vkCmdDrawMeshTasksIndirectNV", 5},
    {"vkCmdDrawMeshTasksNV", 3},
    {"vkCmdDrawMultiEXT", 6},
    {"vkCmdDrawMultiIndexedEXT", 7},
    {"vkCmdEncodeVideoKHR", 2},
    {"vkCmdEndConditionalRenderingEXT", 1},
    {"vkCmdEndDebugUtilsLabelEXT", 1},
    {"vkCmdEndGpaSampleAMD", 3},
    {"vkCmdEndGpaSessionAMD", 2},
    {"vkCmdEndPerTileExecutionQCOM", 2},
    {"vkCmdEndQuery", 3},
    {"vkCmdEndQueryIndexedEXT", 4},
    {"vkCmdEndRenderPass", 1},
    {"vkCmdEndRenderPass2", 2},
    {"vkCmdEndRenderPass2KHR", 2},
    {"vkCmdEndRendering", 1},
    {"vkCmdEndRendering2EXT", 2},
    {"vkCmdEndRendering2KHR", 2},
    {"vkCmdEndRenderingKHR", 1},
    {"vkCmdEndShaderInstrumentationARM", 1},
    {"vkCmdEndTransformFeedback2EXT", 4},
    {"vkCmdEndTransformFeedbackEXT", 5},
    {"vkCmdEndVideoCodingKHR", 2},
    {"vkCmdExecuteCommands", 3},
    {"vkCmdExecuteGeneratedCommandsEXT", 3},
    {"vkCmdExecuteGeneratedCommandsNV", 3},
    {"vkCmdFillBuffer", 5},
    {"vkCmdFillMemoryKHR", 4},
    {"vkCmdInitializeGraphScratchMemoryAMDX", 4},
    {"vkCmdInsertDebugUtilsLabelEXT", 2},
    {"vkCmdNextSubpass", 2},
    {"vkCmdNextSubpass2", 3},
    {"vkCmdNextSubpass2KHR", 3},
    {"vkCmdOpticalFlowExecuteNV", 3},
    {"vkCmdPipelineBarrier", 10},
    {"vkCmdPipelineBarrier2", 2},
    {"vkCmdPipelineBarrier2KHR", 2},
    {"vkCmdPreprocessGeneratedCommandsEXT", 3},
    {"vkCmdPreprocessGeneratedCommandsNV", 2},
    {"vkCmdPushConstants", 6},
    {"vkCmdPushConstants2", 2},
    {"vkCmdPushConstants2KHR", 2},
    {"vkCmdPushDataEXT", 2},
    {"vkCmdPushDescriptorSet", 6},
    {"vkCmdPushDescriptorSet2", 2},
    {"vkCmdPushDescriptorSet2KHR", 2},
    {"vkCmdPushDescriptorSetKHR", 6},
    {"vkCmdPushDescriptorSetWithTemplate", 5},
    {"vkCmdPushDescriptorSetWithTemplate2", 2},
    {"vkCmdPushDescriptorSetWithTemplate2KHR", 2},
    {"vkCmdPushDescriptorSetWithTemplateKHR", 5},
    {"vkCmdRefreshObjectsKHR", 2},
    {"vkCmdResetEvent", 3},
    {"vkCmdResetEvent2", 3},
    {"vkCmdResetEvent2KHR", 3},
    {"vkCmdResetQueryPool", 4},
    {"vkCmdResolveImage", 7},
    {"vkCmdResolveImage2", 2},
    {"vkCmdResolveImage2KHR", 2},
    {"vkCmdSetAlphaToCoverageEnableEXT", 2},
    {"vkCmdSetAlphaToOneEnableEXT", 2},
    {"vkCmdSetAttachmentFeedbackLoopEnableEXT", 2},
    {"vkCmdSetBlendConstants", 2},
    {"vkCmdSetCheckpointNV", 2},
    {"vkCmdSetCoarseSampleOrderNV", 4},
    {"vkCmdSetColorBlendAdvancedEXT", 4},
    {"vkCmdSetColorBlendEnableEXT", 4},
    {"vkCmdSetColorBlendEquationEXT", 4},
    {"vkCmdSetColorWriteEnableEXT", 3},
    {"vkCmdSetColorWriteMaskEXT", 4},
    {"vkCmdSetComputeOccupancyPriorityNV", 2},
    {"vkCmdSetConservativeRasterizationModeEXT", 2},
    {"vkCmdSetCoverageModulationModeNV", 2},
    {"vkCmdSetCoverageModulationTableEnableNV", 2},
    {"vkCmdSetCoverageModulationTableNV", 3},
    {"vkCmdSetCoverageReductionModeNV", 2},
    {"vkCmdSetCoverageToColorEnableNV", 2},
    {"vkCmdSetCoverageToColorLocationNV", 2},
    {"vkCmdSetCullMode", 2},
    {"vkCmdSetCullModeEXT", 2},
    {"vkCmdSetDepthBias", 4},
    {"vkCmdSetDepthBias2EXT", 2},
    {"vkCmdSetDepthBiasEnable", 2},
    {"vkCmdSetDepthBiasEnableEXT", 2},
    {"vkCmdSetDepthBounds", 3},
    {"vkCmdSetDepthBoundsTestEnable", 2},
    {"vkCmdSetDepthBoundsTestEnableEXT", 2},
    {"vkCmdSetDepthClampEnableEXT", 2},
    {"vkCmdSetDepthClampRangeEXT", 3},
    {"vkCmdSetDepthClipEnableEXT", 2},
    {"vkCmdSetDepthClipNegativeOneToOneEXT", 2},
    {"vkCmdSetDepthCompareOp", 2},
    {"vkCmdSetDepthCompareOpEXT", 2},
    {"vkCmdSetDepthTestEnable", 2},
    {"vkCmdSetDepthTestEnableEXT", 2},
    {"vkCmdSetDepthWriteEnable", 2},
    {"vkCmdSetDepthWriteEnableEXT", 2},
    {"vkCmdSetDescriptorBufferOffsets2EXT", 2},
    {"vkCmdSetDescriptorBufferOffsetsEXT", 7},
    {"vkCmdSetDeviceMask", 2},
    {"vkCmdSetDeviceMaskKHR", 2},
    {"vkCmdSetDiscardRectangleEXT", 4},
    {"vkCmdSetDiscardRectangleEnableEXT", 2},
    {"vkCmdSetDiscardRectangleModeEXT", 2},
    {"vkCmdSetDispatchParametersARM", 2},
    {"vkCmdSetEvent", 3},
    {"vkCmdSetEvent2", 3},
    {"vkCmdSetEvent2KHR", 3},
    {"vkCmdSetExclusiveScissorEnableNV", 4},
    {"vkCmdSetExclusiveScissorNV", 4},
    {"vkCmdSetExtraPrimitiveOverestimationSizeEXT", 2},
    {"vkCmdSetFragmentShadingRateEnumNV", 3},
    {"vkCmdSetFragmentShadingRateKHR", 3},
    {"vkCmdSetFrontFace", 2},
    {"vkCmdSetFrontFaceEXT", 2},
    {"vkCmdSetLineRasterizationModeEXT", 2},
    {"vkCmdSetLineStipple", 3},
    {"vkCmdSetLineStippleEXT", 3},
    {"vkCmdSetLineStippleEnableEXT", 2},
    {"vkCmdSetLineStippleKHR", 3},
    {"vkCmdSetLineWidth", 2},
    {"vkCmdSetLogicOpEXT", 2},
    {"vkCmdSetLogicOpEnableEXT", 2},
    {"vkCmdSetPatchControlPointsEXT", 2},
    {"vkCmdSetPerformanceMarkerINTEL", 2},
    {"vkCmdSetPerformanceOverrideINTEL", 2},
    {"vkCmdSetPerformanceStreamMarkerINTEL", 2},
    {"vkCmdSetPolygonModeEXT", 2},
    {"vkCmdSetPrimitiveRestartEnable", 2},
    {"vkCmdSetPrimitiveRestartEnableEXT", 2},
    {"vkCmdSetPrimitiveRestartIndexEXT", 2},
    {"vkCmdSetPrimitiveTopology", 2},
    {"vkCmdSetPrimitiveTopologyEXT", 2},
    {"vkCmdSetProvokingVertexModeEXT", 2},
    {"vkCmdSetRasterizationSamplesEXT", 2},
    {"vkCmdSetRasterizationStreamEXT", 2},
    {"vkCmdSetRasterizerDiscardEnable", 2},
    {"vkCmdSetRasterizerDiscardEnableEXT", 2},
    {"vkCmdSetRayTracingPipelineStackSizeKHR", 2},
    {"vkCmdSetRenderingAttachmentLocations", 2},
    {"vkCmdSetRenderingAttachmentLocationsKHR", 2},
    {"vkCmdSetRenderingInputAttachmentIndices", 2},
    {"vkCmdSetRenderingInputAttachmentIndicesKHR", 2},
    {"vkCmdSetRepresentativeFragmentTestEnableNV", 2},
    {"vkCmdSetSampleLocationsEXT", 2},
    {"vkCmdSetSampleLocationsEnableEXT", 2},
    {"vkCmdSetSampleMaskEXT", 3},
    {"vkCmdSetScissor", 4},
    {"vkCmdSetScissorWithCount", 3},
    {"vkCmdSetScissorWithCountEXT", 3},
    {"vkCmdSetShadingRateImageEnableNV", 2},
    {"vkCmdSetStencilCompareMask", 3},
    {"vkCmdSetStencilOp", 6},
    {"vkCmdSetStencilOpEXT", 6},
    {"vkCmdSetStencilReference", 3},
    {"vkCmdSetStencilTestEnable", 2},
    {"vkCmdSetStencilTestEnableEXT", 2},
    {"vkCmdSetStencilWriteMask", 3},
    {"vkCmdSetTessellationDomainOriginEXT", 2},
    {"vkCmdSetVertexInputEXT", 5},
    {"vkCmdSetViewport", 4},
    {"vkCmdSetViewportShadingRatePaletteNV", 4},
    {"vkCmdSetViewportSwizzleNV", 4},
    {"vkCmdSetViewportWScalingEnableNV", 2},
    {"vkCmdSetViewportWScalingNV", 4},
    {"vkCmdSetViewportWithCount", 3},
    {"vkCmdSetViewportWithCountEXT", 3},
    {"vkCmdSubpassShadingHUAWEI", 1},
    {"vkCmdTraceRaysIndirect2KHR", 2},
    {"vkCmdTraceRaysIndirectKHR", 6},
    {"vkCmdTraceRaysKHR", 8},
    {"vkCmdTraceRaysNV", 15},
    {"vkCmdUpdateBuffer", 5},
    {"vkCmdUpdateMemoryKHR", 5},
    {"vkCmdUpdatePipelineIndirectBufferNV", 3},
    {"vkCmdWaitEvents", 11},
    {"vkCmdWaitEvents2", 4},
    {"vkCmdWaitEvents2KHR", 4},
    {"vkCmdWriteAccelerationStructuresPropertiesKHR", 6},
    {"vkCmdWriteAccelerationStructuresPropertiesNV", 6},
    {"vkCmdWriteBufferMarker2AMD", 5},
    {"vkCmdWriteBufferMarkerAMD", 5},
    {"vkCmdWriteMarkerToMemoryAMD", 2},
    {"vkCmdWriteMicromapsPropertiesEXT", 6},
    {"vkCmdWriteTimestamp", 4},
    {"vkCmdWriteTimestamp2", 4},
    {"vkCmdWriteTimestamp2KHR", 4},
    {"vkCompileDeferredNV", 3},
    {"vkConvertCooperativeVectorMatrixNV", 2},
    {"vkCopyAccelerationStructureKHR", 3},
    {"vkCopyAccelerationStructureToMemoryKHR", 3},
    {"vkCopyImageToImage", 2},
    {"vkCopyImageToImageEXT", 2},
    {"vkCopyImageToMemory", 2},
    {"vkCopyImageToMemoryEXT", 2},
    {"vkCopyMemoryToAccelerationStructureKHR", 3},
    {"vkCopyMemoryToImage", 2},
    {"vkCopyMemoryToImageEXT", 2},
    {"vkCopyMemoryToMicromapEXT", 3},
    {"vkCopyMicromapEXT", 3},
    {"vkCopyMicromapToMemoryEXT", 3},
    {"vkCreateAccelerationStructure2KHR", 4},
    {"vkCreateAccelerationStructureKHR", 4},
    {"vkCreateAccelerationStructureNV", 4},
    {"vkCreateAndroidSurfaceKHR", 4},
    {"vkCreateBuffer", 4},
    {"vkCreateBufferCollectionFUCHSIA", 4},
    {"vkCreateBufferView", 4},
    {"vkCreateCommandPool", 4},
    {"vkCreateComputePipelines", 6},
    {"vkCreateCuFunctionNVX", 4},
    {"vkCreateCuModuleNVX", 4},
    {"vkCreateCudaFunctionNV", 4},
    {"vkCreateCudaModuleNV", 4},
    {"vkCreateDataGraphPipelineSessionARM", 4},
    {"vkCreateDataGraphPipelinesARM", 7},
    {"vkCreateDebugReportCallbackEXT", 4},
    {"vkCreateDebugUtilsMessengerEXT", 4},
    {"vkCreateDeferredOperationKHR", 3},
    {"vkCreateDescriptorPool", 4},
    {"vkCreateDescriptorSetLayout", 4},
    {"vkCreateDescriptorUpdateTemplate", 4},
    {"vkCreateDescriptorUpdateTemplateKHR", 4},
    {"vkCreateDevice", 4},
    {"vkCreateDirectFBSurfaceEXT", 4},
    {"vkCreateDisplayModeKHR", 5},
    {"vkCreateDisplayPlaneSurfaceKHR", 4},
    {"vkCreateEvent", 4},
    {"vkCreateExecutionGraphPipelinesAMDX", 6},
    {"vkCreateExternalComputeQueueNV", 4},
    {"vkCreateFence", 4},
    {"vkCreateFramebuffer", 4},
    {"vkCreateGpaSessionAMD", 4},
    {"vkCreateGraphicsPipelines", 6},
    {"vkCreateHeadlessSurfaceEXT", 4},
    {"vkCreateIOSSurfaceMVK", 4},
    {"vkCreateImage", 4},
    {"vkCreateImagePipeSurfaceFUCHSIA", 4},
    {"vkCreateImageView", 4},
    {"vkCreateIndirectCommandsLayoutEXT", 4},
    {"vkCreateIndirectCommandsLayoutNV", 4},
    {"vkCreateIndirectExecutionSetEXT", 4},
    {"vkCreateInstance", 3},
    {"vkCreateMacOSSurfaceMVK", 4},
    {"vkCreateMetalSurfaceEXT", 4},
    {"vkCreateMicromapEXT", 4},
    {"vkCreateOpticalFlowSessionNV", 4},
    {"vkCreatePipelineBinariesKHR", 4},
    {"vkCreatePipelineCache", 4},
    {"vkCreatePipelineLayout", 4},
    {"vkCreatePrivateDataSlot", 4},
    {"vkCreatePrivateDataSlotEXT", 4},
    {"vkCreateQueryPool", 4},
    {"vkCreateRayTracingPipelinesKHR", 7},
    {"vkCreateRayTracingPipelinesNV", 6},
    {"vkCreateRenderPass", 4},
    {"vkCreateRenderPass2", 4},
    {"vkCreateRenderPass2KHR", 4},
    {"vkCreateSampler", 4},
    {"vkCreateSamplerYcbcrConversion", 4},
    {"vkCreateSamplerYcbcrConversionKHR", 4},
    {"vkCreateScreenSurfaceQNX", 4},
    {"vkCreateSemaphore", 4},
    {"vkCreateSemaphoreSciSyncPoolNV", 4},
    {"vkCreateShaderInstrumentationARM", 4},
    {"vkCreateShaderModule", 4},
    {"vkCreateShadersEXT", 5},
    {"vkCreateSharedSwapchainsKHR", 6},
    {"vkCreateStreamDescriptorSurfaceGGP", 4},
    {"vkCreateSurfaceOHOS", 4},
    {"vkCreateSwapchainKHR", 5},
    {"vkCreateTensorARM", 4},
    {"vkCreateTensorViewARM", 4},
    {"vkCreateUbmSurfaceSEC", 4},
    {"vkCreateValidationCacheEXT", 4},
    {"vkCreateViSurfaceNN", 4},
    {"vkCreateVideoSessionKHR", 4},
    {"vkCreateVideoSessionParametersKHR", 4},
    {"vkCreateWaylandSurfaceKHR", 4},
    {"vkCreateWin32SurfaceKHR", 4},
    {"vkCreateXcbSurfaceKHR", 4},
    {"vkCreateXlibSurfaceKHR", 4},
    {"vkDebugMarkerSetObjectNameEXT", 2},
    {"vkDebugMarkerSetObjectTagEXT", 2},
    {"vkDebugReportMessageEXT", 8},
    {"vkDeferredOperationJoinKHR", 2},
    {"vkDestroyAccelerationStructureKHR", 3},
    {"vkDestroyAccelerationStructureNV", 3},
    {"vkDestroyBuffer", 3},
    {"vkDestroyBufferCollectionFUCHSIA", 3},
    {"vkDestroyBufferView", 3},
    {"vkDestroyCommandPool", 3},
    {"vkDestroyCuFunctionNVX", 3},
    {"vkDestroyCuModuleNVX", 3},
    {"vkDestroyCudaFunctionNV", 3},
    {"vkDestroyCudaModuleNV", 3},
    {"vkDestroyDataGraphPipelineSessionARM", 3},
    {"vkDestroyDebugReportCallbackEXT", 3},
    {"vkDestroyDebugUtilsMessengerEXT", 3},
    {"vkDestroyDeferredOperationKHR", 3},
    {"vkDestroyDescriptorPool", 3},
    {"vkDestroyDescriptorSetLayout", 3},
    {"vkDestroyDescriptorUpdateTemplate", 3},
    {"vkDestroyDescriptorUpdateTemplateKHR", 3},
    {"vkDestroyDevice", 2},
    {"vkDestroyEvent", 3},
    {"vkDestroyExternalComputeQueueNV", 3},
    {"vkDestroyFence", 3},
    {"vkDestroyFramebuffer", 3},
    {"vkDestroyGpaSessionAMD", 3},
    {"vkDestroyImage", 3},
    {"vkDestroyImageView", 3},
    {"vkDestroyIndirectCommandsLayoutEXT", 3},
    {"vkDestroyIndirectCommandsLayoutNV", 3},
    {"vkDestroyIndirectExecutionSetEXT", 3},
    {"vkDestroyInstance", 2},
    {"vkDestroyMicromapEXT", 3},
    {"vkDestroyOpticalFlowSessionNV", 3},
    {"vkDestroyPipeline", 3},
    {"vkDestroyPipelineBinaryKHR", 3},
    {"vkDestroyPipelineCache", 3},
    {"vkDestroyPipelineLayout", 3},
    {"vkDestroyPrivateDataSlot", 3},
    {"vkDestroyPrivateDataSlotEXT", 3},
    {"vkDestroyQueryPool", 3},
    {"vkDestroyRenderPass", 3},
    {"vkDestroySampler", 3},
    {"vkDestroySamplerYcbcrConversion", 3},
    {"vkDestroySamplerYcbcrConversionKHR", 3},
    {"vkDestroySemaphore", 3},
    {"vkDestroySemaphoreSciSyncPoolNV", 3},
    {"vkDestroyShaderEXT", 3},
    {"vkDestroyShaderInstrumentationARM", 3},
    {"vkDestroyShaderModule", 3},
    {"vkDestroySurfaceKHR", 3},
    {"vkDestroySwapchainKHR", 3},
    {"vkDestroyTensorARM", 3},
    {"vkDestroyTensorViewARM", 3},
    {"vkDestroyValidationCacheEXT", 3},
    {"vkDestroyVideoSessionKHR", 3},
    {"vkDestroyVideoSessionParametersKHR", 3},
    {"vkDeviceWaitIdle", 1},
    {"vkDisplayPowerControlEXT", 3},
    {"vkEndCommandBuffer", 1},
    {"vkEnumerateDeviceExtensionProperties", 4},
    {"vkEnumerateDeviceLayerProperties", 3},
    {"vkEnumerateInstanceExtensionProperties", 3},
    {"vkEnumerateInstanceLayerProperties", 2},
    {"vkEnumerateInstanceVersion", 1},
    {"vkEnumeratePhysicalDeviceGroups", 3},
    {"vkEnumeratePhysicalDeviceGroupsKHR", 3},
    {"vkEnumeratePhysicalDeviceQueueFamilyPerformanceCountersByRegionARM", 5},
    {"vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR", 5},
    {"vkEnumeratePhysicalDeviceShaderInstrumentationMetricsARM", 3},
    {"vkEnumeratePhysicalDevices", 3},
    {"vkExportMetalObjectsEXT", 2},
    {"vkFlushMappedMemoryRanges", 3},
    {"vkFreeCommandBuffers", 4},
    {"vkFreeDescriptorSets", 4},
    {"vkFreeMemory", 3},
    {"vkGetAccelerationStructureBuildSizesKHR", 5},
    {"vkGetAccelerationStructureDeviceAddressKHR", 2},
    {"vkGetAccelerationStructureHandleNV", 4},
    {"vkGetAccelerationStructureMemoryRequirementsNV", 3},
    {"vkGetAccelerationStructureOpaqueCaptureDescriptorDataEXT", 3},
    {"vkGetAndroidHardwareBufferPropertiesANDROID", 3},
    {"vkGetBufferCollectionPropertiesFUCHSIA", 3},
    {"vkGetBufferDeviceAddress", 2},
    {"vkGetBufferDeviceAddressEXT", 2},
    {"vkGetBufferDeviceAddressKHR", 2},
    {"vkGetBufferMemoryRequirements", 3},
    {"vkGetBufferMemoryRequirements2", 3},
    {"vkGetBufferMemoryRequirements2KHR", 3},
    {"vkGetBufferOpaqueCaptureAddress", 2},
    {"vkGetBufferOpaqueCaptureAddressKHR", 2},
    {"vkGetBufferOpaqueCaptureDescriptorDataEXT", 3},
    {"vkGetCalibratedTimestampsEXT", 5},
    {"vkGetCalibratedTimestampsKHR", 5},
    {"vkGetClusterAccelerationStructureBuildSizesNV", 3},
    {"vkGetCommandPoolMemoryConsumption", 4},
    {"vkGetCudaModuleCacheNV", 4},
    {"vkGetDataGraphPipelineAvailablePropertiesARM", 4},
    {"vkGetDataGraphPipelinePropertiesARM", 4},
    {"vkGetDataGraphPipelineSessionBindPointRequirementsARM", 4},
    {"vkGetDataGraphPipelineSessionMemoryRequirementsARM", 3},
    {"vkGetDeferredOperationMaxConcurrencyKHR", 2},
    {"vkGetDeferredOperationResultKHR", 2},
    {"vkGetDescriptorEXT", 4},
    {"vkGetDescriptorSetHostMappingVALVE", 3},
    {"vkGetDescriptorSetLayoutBindingOffsetEXT", 4},
    {"vkGetDescriptorSetLayoutHostMappingInfoVALVE", 3},
    {"vkGetDescriptorSetLayoutSizeEXT", 3},
    {"vkGetDescriptorSetLayoutSupport", 3},
    {"vkGetDescriptorSetLayoutSupportKHR", 3},
    {"vkGetDeviceAccelerationStructureCompatibilityKHR", 3},
    {"vkGetDeviceBufferMemoryRequirements", 3},
    {"vkGetDeviceBufferMemoryRequirementsKHR", 3},
    {"vkGetDeviceCombinedImageSamplerIndexNVX", 3},
    {"vkGetDeviceFaultDebugInfoKHR", 2},
    {"vkGetDeviceFaultInfoEXT", 3},
    {"vkGetDeviceFaultReportsKHR", 4},
    {"vkGetDeviceGroupPeerMemoryFeatures", 5},
    {"vkGetDeviceGroupPeerMemoryFeaturesKHR", 5},
    {"vkGetDeviceGroupPresentCapabilitiesKHR", 2},
    {"vkGetDeviceGroupSurfacePresentModes2EXT", 3},
    {"vkGetDeviceGroupSurfacePresentModesKHR", 3},
    {"vkGetDeviceImageMemoryRequirements", 3},
    {"vkGetDeviceImageMemoryRequirementsKHR", 3},
    {"vkGetDeviceImageSparseMemoryRequirements", 4},
    {"vkGetDeviceImageSparseMemoryRequirementsKHR", 4},
    {"vkGetDeviceImageSubresourceLayout", 3},
    {"vkGetDeviceImageSubresourceLayoutKHR", 3},
    {"vkGetDeviceMemoryCommitment", 3},
    {"vkGetDeviceMemoryOpaqueCaptureAddress", 2},
    {"vkGetDeviceMemoryOpaqueCaptureAddressKHR", 2},
    {"vkGetDeviceMicromapCompatibilityEXT", 3},
    {"vkGetDeviceProcAddr", 2},
    {"vkGetDeviceQueue", 4},
    {"vkGetDeviceQueue2", 3},
    {"vkGetDeviceSubpassShadingMaxWorkgroupSizeHUAWEI", 3},
    {"vkGetDeviceTensorMemoryRequirementsARM", 3},
    {"vkGetDisplayModeProperties2KHR", 4},
    {"vkGetDisplayModePropertiesKHR", 4},
    {"vkGetDisplayPlaneCapabilities2KHR", 3},
    {"vkGetDisplayPlaneCapabilitiesKHR", 4},
    {"vkGetDisplayPlaneSupportedDisplaysKHR", 4},
    {"vkGetDrmDisplayEXT", 4},
    {"vkGetDynamicRenderingTilePropertiesQCOM", 3},
    {"vkGetEncodedVideoSessionParametersKHR", 5},
    {"vkGetEventStatus", 2},
    {"vkGetExecutionGraphPipelineNodeIndexAMDX", 4},
    {"vkGetExecutionGraphPipelineScratchSizeAMDX", 3},
    {"vkGetExternalComputeQueueDataNV", 3},
    {"vkGetFaultData", 5},
    {"vkGetFenceFdKHR", 3},
    {"vkGetFenceSciSyncFenceNV", 3},
    {"vkGetFenceSciSyncObjNV", 3},
    {"vkGetFenceStatus", 2},
    {"vkGetFenceWin32HandleKHR", 3},
    {"vkGetFramebufferTilePropertiesQCOM", 4},
    {"vkGetGeneratedCommandsMemoryRequirementsEXT", 3},
    {"vkGetGeneratedCommandsMemoryRequirementsNV", 3},
    {"vkGetGpaDeviceClockInfoAMD", 2},
    {"vkGetGpaSessionResultsAMD", 5},
    {"vkGetGpaSessionStatusAMD", 2},
    {"vkGetImageDrmFormatModifierPropertiesEXT", 3},
    {"vkGetImageMemoryRequirements", 3},
    {"vkGetImageMemoryRequirements2", 3},
    {"vkGetImageMemoryRequirements2KHR", 3},
    {"vkGetImageOpaqueCaptureDataEXT", 4},
    {"vkGetImageOpaqueCaptureDescriptorDataEXT", 3},
    {"vkGetImageSparseMemoryRequirements", 4},
    {"vkGetImageSparseMemoryRequirements2", 4},
    {"vkGetImageSparseMemoryRequirements2KHR", 4},
    {"vkGetImageSubresourceLayout", 4},
    {"vkGetImageSubresourceLayout2", 4},
    {"vkGetImageSubresourceLayout2EXT", 4},
    {"vkGetImageSubresourceLayout2KHR", 4},
    {"vkGetImageViewAddressNVX", 3},
    {"vkGetImageViewHandle64NVX", 2},
    {"vkGetImageViewHandleNVX", 2},
    {"vkGetImageViewOpaqueCaptureDescriptorDataEXT", 3},
    {"vkGetInstanceProcAddr", 2},
    {"vkGetLatencyTimingsLegacyNV", 2},
    {"vkGetLatencyTimingsNV", 3},
    {"vkGetMemoryAndroidHardwareBufferANDROID", 3},
    {"vkGetMemoryFdKHR", 3},
    {"vkGetMemoryFdPropertiesKHR", 4},
    {"vkGetMemoryHostPointerPropertiesEXT", 4},
    {"vkGetMemoryMetalHandleEXT", 3},
    {"vkGetMemoryMetalHandlePropertiesEXT", 4},
    {"vkGetMemoryNativeBufferOHOS", 3},
    {"vkGetMemoryRemoteAddressNV", 3},
    {"vkGetMemorySciBufNV", 3},
    {"vkGetMemoryWin32HandleKHR", 3},
    {"vkGetMemoryWin32HandleNV", 4},
    {"vkGetMemoryWin32HandlePropertiesKHR", 4},
    {"vkGetMemoryZirconHandleFUCHSIA", 3},
    {"vkGetMemoryZirconHandlePropertiesFUCHSIA", 4},
    {"vkGetMicromapBuildSizesEXT", 4},
    {"vkGetNativeBufferPropertiesOHOS", 3},
    {"vkGetPartitionedAccelerationStructuresBuildSizesNV", 3},
    {"vkGetPastPresentationTimingEXT", 3},
    {"vkGetPastPresentationTimingGOOGLE", 4},
    {"vkGetPerformanceParameterINTEL", 3},
    {"vkGetPhysicalDeviceCalibrateableTimeDomainsEXT", 3},
    {"vkGetPhysicalDeviceCalibrateableTimeDomainsKHR", 3},
    {"vkGetPhysicalDeviceCooperativeMatrixFlexibleDimensionsPropertiesNV", 3},
    {"vkGetPhysicalDeviceCooperativeMatrixProperties2EXT", 4},
    {"vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR", 3},
    {"vkGetPhysicalDeviceCooperativeMatrixPropertiesNV", 3},
    {"vkGetPhysicalDeviceCooperativeVectorPropertiesNV", 3},
    {"vkGetPhysicalDeviceDescriptorSizeEXT", 2},
    {"vkGetPhysicalDeviceDirectFBPresentationSupportEXT", 3},
    {"vkGetPhysicalDeviceDisplayPlaneProperties2KHR", 3},
    {"vkGetPhysicalDeviceDisplayPlanePropertiesKHR", 3},
    {"vkGetPhysicalDeviceDisplayProperties2KHR", 3},
    {"vkGetPhysicalDeviceDisplayPropertiesKHR", 3},
    {"vkGetPhysicalDeviceExternalBufferProperties", 3},
    {"vkGetPhysicalDeviceExternalBufferPropertiesKHR", 3},
    {"vkGetPhysicalDeviceExternalFenceProperties", 3},
    {"vkGetPhysicalDeviceExternalFencePropertiesKHR", 3},
    {"vkGetPhysicalDeviceExternalImageFormatPropertiesNV", 8},
    {"vkGetPhysicalDeviceExternalMemorySciBufPropertiesNV", 4},
    {"vkGetPhysicalDeviceExternalSemaphoreProperties", 3},
    {"vkGetPhysicalDeviceExternalSemaphorePropertiesKHR", 3},
    {"vkGetPhysicalDeviceExternalTensorPropertiesARM", 3},
    {"vkGetPhysicalDeviceFeatures", 2},
    {"vkGetPhysicalDeviceFeatures2", 2},
    {"vkGetPhysicalDeviceFeatures2KHR", 2},
    {"vkGetPhysicalDeviceFormatProperties", 3},
    {"vkGetPhysicalDeviceFormatProperties2", 3},
    {"vkGetPhysicalDeviceFormatProperties2KHR", 3},
    {"vkGetPhysicalDeviceFragmentShadingRatesKHR", 3},
    {"vkGetPhysicalDeviceImageFormatProperties", 7},
    {"vkGetPhysicalDeviceImageFormatProperties2", 3},
    {"vkGetPhysicalDeviceImageFormatProperties2KHR", 3},
    {"vkGetPhysicalDeviceMemoryProperties", 2},
    {"vkGetPhysicalDeviceMemoryProperties2", 2},
    {"vkGetPhysicalDeviceMemoryProperties2KHR", 2},
    {"vkGetPhysicalDeviceMultisamplePropertiesEXT", 3},
    {"vkGetPhysicalDeviceOpticalFlowImageFormatsNV", 4},
    {"vkGetPhysicalDevicePresentRectanglesKHR", 4},
    {"vkGetPhysicalDeviceProperties", 2},
    {"vkGetPhysicalDeviceProperties2", 2},
    {"vkGetPhysicalDeviceProperties2KHR", 2},
    {"vkGetPhysicalDeviceQueueFamilyDataGraphEngineOperationPropertiesARM", 4},
    {"vkGetPhysicalDeviceQueueFamilyDataGraphOpticalFlowImageFormatsARM", 6},
    {"vkGetPhysicalDeviceQueueFamilyDataGraphProcessingEnginePropertiesARM", 3},
    {"vkGetPhysicalDeviceQueueFamilyDataGraphPropertiesARM", 4},
    {"vkGetPhysicalDeviceQueueFamilyPerformanceQueryPassesKHR", 3},
    {"vkGetPhysicalDeviceQueueFamilyProperties", 3},
    {"vkGetPhysicalDeviceQueueFamilyProperties2", 3},
    {"vkGetPhysicalDeviceQueueFamilyProperties2KHR", 3},
    {"vkGetPhysicalDeviceRefreshableObjectTypesKHR", 3},
    {"vkGetPhysicalDeviceSciBufAttributesNV", 2},
    {"vkGetPhysicalDeviceSciSyncAttributesNV", 3},
    {"vkGetPhysicalDeviceScreenPresentationSupportQNX", 3},
    {"vkGetPhysicalDeviceSparseImageFormatProperties", 8},
    {"vkGetPhysicalDeviceSparseImageFormatProperties2", 4},
    {"vkGetPhysicalDeviceSparseImageFormatProperties2KHR", 4},
    {"vkGetPhysicalDeviceSupportedFramebufferMixedSamplesCombinationsNV", 3},
    {"vkGetPhysicalDeviceSurfaceCapabilities2EXT", 3},
    {"vkGetPhysicalDeviceSurfaceCapabilities2KHR", 3},
    {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", 3},
    {"vkGetPhysicalDeviceSurfaceFormats2KHR", 4},
    {"vkGetPhysicalDeviceSurfaceFormatsKHR", 4},
    {"vkGetPhysicalDeviceSurfacePresentModes2EXT", 4},
    {"vkGetPhysicalDeviceSurfacePresentModesKHR", 4},
    {"vkGetPhysicalDeviceSurfaceSupportKHR", 4},
    {"vkGetPhysicalDeviceToolProperties", 3},
    {"vkGetPhysicalDeviceToolPropertiesEXT", 3},
    {"vkGetPhysicalDeviceUbmPresentationSupportSEC", 3},
    {"vkGetPhysicalDeviceVideoCapabilitiesKHR", 3},
    {"vkGetPhysicalDeviceVideoEncodeQualityLevelPropertiesKHR", 3},
    {"vkGetPhysicalDeviceVideoFormatPropertiesKHR", 4},
    {"vkGetPhysicalDeviceWaylandPresentationSupportKHR", 3},
    {"vkGetPhysicalDeviceWin32PresentationSupportKHR", 2},
    {"vkGetPhysicalDeviceXcbPresentationSupportKHR", 4},
    {"vkGetPhysicalDeviceXlibPresentationSupportKHR", 4},
    {"vkGetPipelineBinaryDataKHR", 5},
    {"vkGetPipelineCacheData", 4},
    {"vkGetPipelineExecutableInternalRepresentationsKHR", 4},
    {"vkGetPipelineExecutablePropertiesKHR", 4},
    {"vkGetPipelineExecutableStatisticsKHR", 4},
    {"vkGetPipelineIndirectDeviceAddressNV", 2},
    {"vkGetPipelineIndirectMemoryRequirementsNV", 3},
    {"vkGetPipelineKeyKHR", 3},
    {"vkGetPipelinePropertiesEXT", 3},
    {"vkGetPrivateData", 5},
    {"vkGetPrivateDataEXT", 5},
    {"vkGetQueryPoolResults", 8},
    {"vkGetQueueCheckpointData2NV", 3},
    {"vkGetQueueCheckpointDataNV", 3},
    {"vkGetRandROutputDisplayEXT", 4},
    {"vkGetRayTracingCaptureReplayShaderGroupHandlesKHR", 6},
    {"vkGetRayTracingShaderGroupHandlesKHR", 6},
    {"vkGetRayTracingShaderGroupHandlesNV", 6},
    {"vkGetRayTracingShaderGroupStackSizeKHR", 4},
    {"vkGetRefreshCycleDurationGOOGLE", 3},
    {"vkGetRenderAreaGranularity", 3},
    {"vkGetRenderingAreaGranularity", 3},
    {"vkGetRenderingAreaGranularityKHR", 3},
    {"vkGetSamplerOpaqueCaptureDescriptorDataEXT", 3},
    {"vkGetScreenBufferPropertiesQNX", 3},
    {"vkGetSemaphoreCounterValue", 3},
    {"vkGetSemaphoreCounterValueKHR", 3},
    {"vkGetSemaphoreFdKHR", 3},
    {"vkGetSemaphoreSciSyncObjNV", 3},
    {"vkGetSemaphoreWin32HandleKHR", 3},
    {"vkGetSemaphoreZirconHandleFUCHSIA", 3},
    {"vkGetShaderBinaryDataEXT", 4},
    {"vkGetShaderInfoAMD", 6},
    {"vkGetShaderInstrumentationValuesARM", 5},
    {"vkGetShaderModuleCreateInfoIdentifierEXT", 3},
    {"vkGetShaderModuleIdentifierEXT", 3},
    {"vkGetSleepStatusLegacyNV", 2},
    {"vkGetSwapchainCounterEXT", 4},
    {"vkGetSwapchainGrallocUsage2ANDROID", 6},
    {"vkGetSwapchainGrallocUsageANDROID", 4},
    {"vkGetSwapchainGrallocUsageOHOS", 4},
    {"vkGetSwapchainImagesKHR", 4},
    {"vkGetSwapchainStatusKHR", 2},
    {"vkGetSwapchainTimeDomainPropertiesEXT", 4},
    {"vkGetSwapchainTimingPropertiesEXT", 4},
    {"vkGetTensorMemoryRequirementsARM", 3},
    {"vkGetTensorOpaqueCaptureDataARM", 4},
    {"vkGetTensorOpaqueCaptureDescriptorDataARM", 3},
    {"vkGetTensorViewOpaqueCaptureDescriptorDataARM", 3},
    {"vkGetValidationCacheDataEXT", 4},
    {"vkGetVideoSessionMemoryRequirementsKHR", 4},
    {"vkGetWinrtDisplayNV", 3},
    {"vkImportFenceFdKHR", 2},
    {"vkImportFenceSciSyncFenceNV", 2},
    {"vkImportFenceSciSyncObjNV", 2},
    {"vkImportFenceWin32HandleKHR", 2},
    {"vkImportSemaphoreFdKHR", 2},
    {"vkImportSemaphoreSciSyncObjNV", 2},
    {"vkImportSemaphoreWin32HandleKHR", 2},
    {"vkImportSemaphoreZirconHandleFUCHSIA", 2},
    {"vkInitializePerformanceApiINTEL", 2},
    {"vkInvalidateMappedMemoryRanges", 3},
    {"vkLatencySleepLegacyNV", 3},
    {"vkLatencySleepNV", 3},
    {"vkMapMemory", 6},
    {"vkMapMemory2", 3},
    {"vkMapMemory2KHR", 3},
    {"vkMergePipelineCaches", 4},
    {"vkMergeValidationCachesEXT", 4},
    {"vkQueueBeginDebugUtilsLabelEXT", 2},
    {"vkQueueBindSparse", 4},
    {"vkQueueEndDebugUtilsLabelEXT", 1},
    {"vkQueueInsertDebugUtilsLabelEXT", 2},
    {"vkQueueNotifyOutOfBandLegacyNV", 2},
    {"vkQueueNotifyOutOfBandNV", 2},
    {"vkQueuePresentKHR", 2},
    {"vkQueueSetPerfHintQCOM", 2},
    {"vkQueueSetPerformanceConfigurationINTEL", 2},
    {"vkQueueSignalReleaseImageANDROID", 5},
    {"vkQueueSignalReleaseImageOHOS", 5},
    {"vkQueueSubmit", 4},
    {"vkQueueSubmit2", 4},
    {"vkQueueSubmit2KHR", 4},
    {"vkQueueWaitIdle", 1},
    {"vkRegisterCustomBorderColorEXT", 4},
    {"vkRegisterDeviceEventEXT", 4},
    {"vkRegisterDisplayEventEXT", 5},
    {"vkReleaseCapturedPipelineDataKHR", 3},
    {"vkReleaseDisplayEXT", 2},
    {"vkReleaseFullScreenExclusiveModeEXT", 2},
    {"vkReleasePerformanceConfigurationINTEL", 2},
    {"vkReleaseProfilingLockKHR", 1},
    {"vkReleaseSwapchainImagesEXT", 2},
    {"vkReleaseSwapchainImagesKHR", 2},
    {"vkResetCommandBuffer", 2},
    {"vkResetCommandPool", 3},
    {"vkResetDescriptorPool", 3},
    {"vkResetEvent", 2},
    {"vkResetFences", 3},
    {"vkResetGpaSessionAMD", 2},
    {"vkResetQueryPool", 4},
    {"vkResetQueryPoolEXT", 4},
    {"vkSetBufferCollectionBufferConstraintsFUCHSIA", 3},
    {"vkSetBufferCollectionImageConstraintsFUCHSIA", 3},
    {"vkSetDebugUtilsObjectNameEXT", 2},
    {"vkSetDebugUtilsObjectTagEXT", 2},
    {"vkSetDeviceMemoryPriorityEXT", 3},
    {"vkSetEvent", 2},
    {"vkSetGpaDeviceClockModeAMD", 2},
    {"vkSetHdrMetadataEXT", 4},
    {"vkSetLatencyMarkerLegacyNV", 3},
    {"vkSetLatencyMarkerNV", 3},
    {"vkSetLatencySleepModeLegacyNV", 4},
    {"vkSetLatencySleepModeNV", 3},
    {"vkSetLocalDimmingAMD", 3},
    {"vkSetPrivateData", 5},
    {"vkSetPrivateDataEXT", 5},
    {"vkSetSwapchainPresentTimingQueueSizeEXT", 3},
    {"vkShutdownLatencyDeviceLegacyNV", 1},
    {"vkSignalSemaphore", 2},
    {"vkSignalSemaphoreKHR", 2},
    {"vkSubmitDebugUtilsMessageEXT", 4},
    {"vkTransitionImageLayout", 3},
    {"vkTransitionImageLayoutEXT", 3},
    {"vkTrimCommandPool", 3},
    {"vkTrimCommandPoolKHR", 3},
    {"vkUninitializePerformanceApiINTEL", 1},
    {"vkUnmapMemory", 2},
    {"vkUnmapMemory2", 2},
    {"vkUnmapMemory2KHR", 2},
    {"vkUnregisterCustomBorderColorEXT", 2},
    {"vkUpdateDescriptorSetWithTemplate", 4},
    {"vkUpdateDescriptorSetWithTemplateKHR", 4},
    {"vkUpdateDescriptorSets", 5},
    {"vkUpdateIndirectExecutionSetPipelineEXT", 4},
    {"vkUpdateIndirectExecutionSetShaderEXT", 4},
    {"vkUpdateVideoSessionParametersKHR", 3},
    {"vkWaitForFences", 5},
    {"vkWaitForPresent2KHR", 3},
    {"vkWaitForPresentKHR", 4},
    {"vkWaitSemaphores", 3},
    {"vkWaitSemaphoresKHR", 3},
    {"vkWriteAccelerationStructuresPropertiesKHR", 7},
    {"vkWriteMicromapsPropertiesEXT", 7},
    {"vkWriteResourceDescriptorsEXT", 4},
    {"vkWriteSamplerDescriptorsEXT", 4},
};

static int ArgCountFor(const char* name) {
    for (const ArgCount& entry : kArgCounts) {
        if (std::strcmp(entry.name, name) == 0) {
            return entry.count;
        }
    }
    return -1;
}

struct VulkanBridge {
    PfnNativeGipa gipa{};
    PfnNativeGdpa gdpa{};
    VkInstance instance{};
    std::mutex mutex;
    std::unordered_map<std::string, u64> thunks;
    u8* page{};
    size_t used{};
};

VulkanBridge& VkBridge() {
    static VulkanBridge bridge;
    return bridge;
}

u64 MakeThunk(const char* name, void* target, int argc) {
    VulkanBridge& bridge = VkBridge();
    std::scoped_lock lock{bridge.mutex};
    if (const auto it = bridge.thunks.find(name); it != bridge.thunks.end()) {
        return it->second;
    }
    if (bridge.page == nullptr || bridge.used + 64 > (1U << 20)) {
        bridge.page = static_cast<u8*>(mmap(nullptr, 1U << 20, PROT_READ | PROT_WRITE | PROT_EXEC,
                                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        bridge.used = 0;
        if (reinterpret_cast<void*>(bridge.page) == MAP_FAILED) {
            bridge.page = nullptr;
            return 0;
        }
    }
    u8* code = bridge.page + bridge.used;
    bridge.used += 64;
    code[0] = 0x49;
    code[1] = 0xBB;
    std::memcpy(code + 2, &target, sizeof(target));
    code[10] = 0x41;
    code[11] = 0xBA;
    const u32 count = static_cast<u32>(argc);
    std::memcpy(code + 12, &count, sizeof(count));
    const u64 bridge_addr = reinterpret_cast<u64>(&apex_nr_vk_bridge);
    code[16] = 0x48;
    code[17] = 0xB8;
    std::memcpy(code + 18, &bridge_addr, sizeof(bridge_addr));
    code[26] = 0xFF;
    code[27] = 0xE0;
    const u64 address = reinterpret_cast<u64>(code);
    bridge.thunks.emplace(name, address);
    return address;
}

using VkCmdSetLineWidthNative = void (*)(VkCommandBuffer, f32);
using VkCmdSetDepthBiasNative = void (*)(VkCommandBuffer, f32, f32, f32);
using VkCmdSetDepthBoundsNative = void (*)(VkCommandBuffer, f32, f32);
using VkCmdSetOverestimationNative = void (*)(VkCommandBuffer, f32);
using VkSetMemoryPriorityNative = void (*)(VkDevice, f32);
void* g_native_line_width{};
void* g_native_depth_bias{};
void* g_native_depth_bounds{};
void* g_native_overestimation{};
void* g_native_memory_priority{};
extern "C" __attribute__((ms_abi)) void vk_cmd_set_line_width_win(VkCommandBuffer cmd, f32 width) {
    if (g_native_line_width != nullptr) {
        reinterpret_cast<VkCmdSetLineWidthNative>(g_native_line_width)(cmd, width);
    }
}
extern "C" __attribute__((ms_abi)) void vk_cmd_set_depth_bias_win(VkCommandBuffer cmd, f32 constant,
                                                                  f32 clamp, f32 slope) {
    if (g_native_depth_bias != nullptr) {
        reinterpret_cast<VkCmdSetDepthBiasNative>(g_native_depth_bias)(cmd, constant, clamp, slope);
    }
}
extern "C" __attribute__((ms_abi)) void vk_cmd_set_depth_bounds_win(VkCommandBuffer cmd, f32 min_depth,
                                                                    f32 max_depth) {
    if (g_native_depth_bounds != nullptr) {
        reinterpret_cast<VkCmdSetDepthBoundsNative>(g_native_depth_bounds)(cmd, min_depth,
                                                                          max_depth);
    }
}
extern "C" __attribute__((ms_abi)) void vk_cmd_set_overestimation_win(VkCommandBuffer cmd,
                                                                      f32 value) {
    if (g_native_overestimation != nullptr) {
        reinterpret_cast<VkCmdSetOverestimationNative>(g_native_overestimation)(cmd, value);
    }
}
extern "C" __attribute__((ms_abi)) void vk_set_memory_priority_win(VkDevice dev, f32 value) {
    if (g_native_memory_priority != nullptr) {
        reinterpret_cast<VkSetMemoryPriorityNative>(g_native_memory_priority)(dev, value);
    }
}

u64 ResolveVulkan(const char* name, u64 handle, bool device) {
    if (name == nullptr) {
        return 0;
    }
    if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<u64>(&apex_nr_vk_get_instance_proc_addr);
    }
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<u64>(&apex_nr_vk_get_device_proc_addr);
    }
    VulkanBridge& bridge = VkBridge();
    void* target = nullptr;
    if (device && bridge.gdpa != nullptr) {
        target = bridge.gdpa(reinterpret_cast<VkDevice>(handle), name);
    }
    if (target == nullptr && bridge.gipa != nullptr) {
        target = bridge.gipa(device ? bridge.instance : reinterpret_cast<VkInstance>(handle), name);
    }
    if (target == nullptr && bridge.gipa != nullptr) {
        target = bridge.gipa(bridge.instance, name);
    }
    if (target == nullptr) {
        return 0;
    }
    const int argc = ArgCountFor(name);
    if (argc < 0) {
        return 0;
    }
    if (std::strcmp(name, "vkCmdSetLineWidth") == 0) {
        g_native_line_width = target;
        return reinterpret_cast<u64>(&vk_cmd_set_line_width_win);
    }
    if (std::strcmp(name, "vkCmdSetDepthBias") == 0) {
        g_native_depth_bias = target;
        return reinterpret_cast<u64>(&vk_cmd_set_depth_bias_win);
    }
    if (std::strcmp(name, "vkCmdSetDepthBounds") == 0) {
        g_native_depth_bounds = target;
        return reinterpret_cast<u64>(&vk_cmd_set_depth_bounds_win);
    }
    if (std::strcmp(name, "vkCmdSetExtraPrimitiveOverestimationSizeEXT") == 0) {
        g_native_overestimation = target;
        return reinterpret_cast<u64>(&vk_cmd_set_overestimation_win);
    }
    if (std::strcmp(name, "vkSetDeviceMemoryPriorityEXT") == 0) {
        g_native_memory_priority = target;
        return reinterpret_cast<u64>(&vk_set_memory_priority_win);
    }
    return MakeThunk(name, target, argc);
}

}

extern "C" __attribute__((ms_abi)) u64 apex_nr_vk_get_instance_proc_addr(
    u64 instance, const char* name, u64, u64, u64, u64, u64, u64) {
    return ResolveVulkan(name, instance, false);
}

extern "C" __attribute__((ms_abi)) u64 apex_nr_vk_get_device_proc_addr(
    u64 device, const char* name, u64, u64, u64, u64, u64, u64) {
    return ResolveVulkan(name, device, true);
}

namespace {

struct Params;

struct NgxValue {
    enum class Kind { U64, F32, F64, U32, I32, Ptr } kind{Kind::U64};
    u64 u{};
    f32 f{};
    f64 d{};
    void* p{};

    f64 AsDouble() const {
        switch (kind) {
        case Kind::U64:
            return static_cast<f64>(u);
        case Kind::F32:
            return static_cast<f64>(f);
        case Kind::F64:
            return d;
        case Kind::U32:
            return static_cast<f64>(static_cast<u32>(u));
        case Kind::I32:
            return static_cast<f64>(static_cast<s32>(u));
        default:
            return 0.0;
        }
    }

    u64 AsU64() const {
        switch (kind) {
        case Kind::U64:
            return u;
        case Kind::F32:
            return static_cast<u64>(static_cast<s64>(f));
        case Kind::F64:
            return static_cast<u64>(d);
        case Kind::U32:
            return static_cast<u32>(u);
        case Kind::I32:
            return static_cast<u64>(static_cast<s64>(static_cast<s32>(u)));
        default:
            return 0;
        }
    }
};

using SetPtrFn = void (__attribute__((ms_abi)) *)(Params*, const char*, void*);
using SetU64Fn = void (__attribute__((ms_abi)) *)(Params*, const char*, u64);
using SetF32Fn = void (__attribute__((ms_abi)) *)(Params*, const char*, f32);
using SetF64Fn = void (__attribute__((ms_abi)) *)(Params*, const char*, f64);
using SetU32Fn = void (__attribute__((ms_abi)) *)(Params*, const char*, u32);
using SetI32Fn = void (__attribute__((ms_abi)) *)(Params*, const char*, s32);
using GetPtrFn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, void**);
using GetU64Fn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, u64*);
using GetF32Fn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, f32*);
using GetF64Fn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, f64*);
using GetU32Fn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, u32*);
using GetI32Fn = u32 (__attribute__((ms_abi)) *)(const Params*, const char*, s32*);
using ResetFn = void (__attribute__((ms_abi)) *)(Params*);

struct ParamsVTable {
    SetPtrFn set_ptr;
    SetPtrFn set_d3d12;
    SetPtrFn set_d3d11;
    SetI32Fn set_i32;
    SetU32Fn set_u32;
    SetF64Fn set_f64;
    SetF32Fn set_f32;
    SetU64Fn set_u64;
    GetPtrFn get_ptr;
    GetPtrFn get_d3d12;
    GetPtrFn get_d3d11;
    GetI32Fn get_i32;
    GetU32Fn get_u32;
    GetF64Fn get_f64;
    GetF32Fn get_f32;
    GetU64Fn get_u64;
    ResetFn reset;
};

struct Params {
    ParamsVTable* vtable;
    std::mutex* mutex;
    std::unordered_map<std::string, NgxValue>* values;
};

__attribute__((ms_abi)) void Put(Params* p, const char* name, NgxValue value) {
    if (p == nullptr || name == nullptr) {
        return;
    }
    std::scoped_lock lock{*p->mutex};
    (*p->values)[name] = value;
}

__attribute__((ms_abi)) bool Find(const Params* p, const char* name, NgxValue& out) {
    if (p == nullptr || name == nullptr) {
        return false;
    }
    std::scoped_lock lock{*p->mutex};
    const auto it = p->values->find(name);
    if (it == p->values->end()) {
        return false;
    }
    out = it->second;
    return true;
}

__attribute__((ms_abi)) void SetU64(Params* p, const char* n, u64 v) {
    Put(p, n, {NgxValue::Kind::U64, v, 0.0f, 0.0, nullptr});
}
__attribute__((ms_abi)) void SetF32(Params* p, const char* n, f32 v) {
    Put(p, n, {NgxValue::Kind::F32, 0, v, 0.0, nullptr});
}
__attribute__((ms_abi)) void SetF64(Params* p, const char* n, f64 v) {
    Put(p, n, {NgxValue::Kind::F64, 0, 0.0f, v, nullptr});
}
__attribute__((ms_abi)) void SetU32(Params* p, const char* n, u32 v) {
    Put(p, n, {NgxValue::Kind::U32, v, 0.0f, 0.0, nullptr});
}
__attribute__((ms_abi)) void SetI32(Params* p, const char* n, s32 v) {
    Put(p, n, {NgxValue::Kind::I32, static_cast<u64>(static_cast<s64>(v)), 0.0f, 0.0, nullptr});
}
__attribute__((ms_abi)) void SetPtr(Params* p, const char* n, void* v) {
    Put(p, n, {NgxValue::Kind::Ptr, reinterpret_cast<u64>(v), 0.0f, 0.0, v});
}
__attribute__((ms_abi)) u32 GiveU64(const Params* p, const char* n, u64* out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = v.AsU64();
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) u32 GiveF32(const Params* p, const char* n, f32* out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = static_cast<f32>(v.AsDouble());
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) u32 GiveF64(const Params* p, const char* n, f64* out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = v.AsDouble();
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) u32 GiveU32(const Params* p, const char* n, u32* out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = static_cast<u32>(v.AsU64());
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) u32 GiveI32(const Params* p, const char* n, s32* out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = static_cast<s32>(v.AsU64());
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) u32 GivePtr(const Params* p, const char* n, void** out) {
    NgxValue v;
    if (!Find(p, n, v) || out == nullptr) {
        return NGX_FAIL;
    }
    *out = v.kind == NgxValue::Kind::Ptr ? v.p : reinterpret_cast<void*>(v.AsU64());
    return NGX_SUCCESS;
}
__attribute__((ms_abi)) void ResetParams(Params* p) {
    if (p == nullptr) {
        return;
    }
    std::scoped_lock lock{*p->mutex};
    p->values->clear();
}

ParamsVTable g_params_vtable{
    SetPtr, SetPtr, SetPtr, SetI32, SetU32, SetF64, SetF32, SetU64,
    GivePtr, GivePtr, GivePtr, GiveI32, GiveU32, GiveF64, GiveF32, GiveU64, ResetParams,
};

Params* NewParams() {
    auto* p = new Params();
    p->vtable = &g_params_vtable;
    p->mutex = new std::mutex();
    p->values = new std::unordered_map<std::string, NgxValue>();
    return p;
}

void DeleteParams(Params* p) {
    if (p == nullptr) {
        return;
    }
    delete p->values;
    delete p->mutex;
    delete p;
}

}

extern "C" __attribute__((ms_abi)) void SetParamU64(void* p, const char* n, u64 v) {
    SetU64(static_cast<Params*>(p), n, v);
}
extern "C" __attribute__((ms_abi)) void SetParamU32(void* p, const char* n, u32 v) {
    SetU32(static_cast<Params*>(p), n, v);
}
extern "C" __attribute__((ms_abi)) void SetParamF32(void* p, const char* n, f32 v) {
    SetF32(static_cast<Params*>(p), n, v);
}
extern "C" __attribute__((ms_abi)) void SetParamPtr(void* p, const char* n, void* v) {
    SetPtr(static_cast<Params*>(p), n, v);
}
extern "C" __attribute__((ms_abi)) void ResetParamMap(void* p) {
    ResetParams(static_cast<Params*>(p));
}
extern "C" __attribute__((ms_abi)) u32 GetParamU32(void* p, const char* n, u32* out) {
    return GiveU32(static_cast<Params*>(p), n, out);
}

namespace {

constexpr u16 DOS_MAGIC = 0x5A4D;
constexpr u32 PE_SIGNATURE = 0x00004550;
constexpr u64 ERROR_FILE_NOT_FOUND = 2;
constexpr u64 ERROR_ACCESS_DENIED = 5;
constexpr u64 ERROR_PATH_NOT_FOUND = 3;

struct Section {
    u32 va{};
    u32 vsize{};
    u32 raw{};
    u32 rawsize{};
};

struct LoadedImage {
    std::string dll_path;
    std::string dll_win_path;
    u64 base{};
    u64 image_size{};
    std::map<std::string, u64> exports;
    std::map<std::string, u64> import_names;
    u64 tls_dir{};
    u64 tls_start{};
    u64 tls_end{};
    u64 tls_callbacks{};
    u32 tls_zero{};
};

std::mutex g_state_mutex;
LoadedImage g_image;
std::vector<u8> g_image_bytes;
std::atomic<u64> g_next_handle{0x2000};
std::atomic<u64> g_qpc_bias_us{};
u64 g_deferred_cleanup{};
std::mutex g_handle_mutex;
std::unordered_map<u64, void*> g_handles;
std::mutex g_find_mutex;

void* g_process_heap = reinterpret_cast<void*>(1);

struct ThreadState {
    std::mutex mutex;
    std::condition_variable cv;
    bool finished{};
    u32 exit_code{};
};

struct EventState {
    std::mutex mutex;
    std::condition_variable cv;
    bool manual_reset{};
    bool signaled{};
};

thread_local u32 t_last_error{};
thread_local void* t_teb{};
thread_local u64 t_win_thread_id{};
thread_local void* t_fls[512]{};
thread_local ThreadState* t_thread_state{};

std::string Utf16ToUtf8(const u16* text, size_t max_len = static_cast<size_t>(-1)) {
    std::string out;
    if (text == nullptr) {
        return out;
    }
    for (size_t i = 0; i < max_len && text[i] != 0; ++i) {
        u32 c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < max_len && text[i + 1] >= 0xDC00 &&
            text[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (text[++i] - 0xDC00);
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::u16string Utf8ToUtf16(const char* text, size_t max_len = static_cast<size_t>(-1)) {
    std::u16string out;
    if (text == nullptr) {
        return out;
    }
    size_t i = 0;
    while (i < max_len && text[i] != 0) {
        const u8 c = static_cast<u8>(text[i]);
        u32 cp = 0;
        if (c < 0x80) {
            cp = c;
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < max_len) {
            cp = ((c & 0x1F) << 6) | (static_cast<u8>(text[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < max_len) {
            cp = ((c & 0x0F) << 12) | ((static_cast<u8>(text[i + 1]) & 0x3F) << 6) |
                 (static_cast<u8>(text[i + 2]) & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < max_len) {
            cp = ((c & 0x07) << 18) | ((static_cast<u8>(text[i + 1]) & 0x3F) << 12) |
                 ((static_cast<u8>(text[i + 2]) & 0x3F) << 6) |
                 (static_cast<u8>(text[i + 3]) & 0x3F);
            i += 4;
        } else {
            cp = c;
            ++i;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

std::string HostFromWinPath(const std::string& path) {
    std::string s = path;
    std::replace(s.begin(), s.end(), '\\', '/');
    if (s.size() >= 2 && s[1] == ':') {
        if (s[0] == 'Z' || s[0] == 'z') {
            return s.substr(2);
        }
        if (s[0] == 'C' || s[0] == 'c') {
            return s.substr(2);
        }
    }
    return s;
}

std::string WinPathFromHost(const std::filesystem::path& path) {
    std::string s = std::filesystem::absolute(path).generic_string();
    std::replace(s.begin(), s.end(), '/', '\\');
    return "Z:" + s;
}

struct Handle {
    enum class Kind { File, Event, Thread, Process, Module } kind{Kind::File};
    int fd{-1};
    void* object{};
    std::string name;
    int flags{};
    std::shared_ptr<ThreadState> thread;
    std::shared_ptr<EventState> event;
};

struct FindState {
    std::vector<std::string> names;
    size_t index{};
    std::string pattern;
};

u64 NewHandle(Handle handle) {
    auto* object = new Handle(std::move(handle));
    const u64 value = g_next_handle.fetch_add(8);
    std::scoped_lock lock{g_handle_mutex};
    g_handles[value] = object;
    return value;
}

Handle* LookupHandle(u64 value) {
    if (value == static_cast<u64>(-1) || value == static_cast<u64>(-2)) {
        return nullptr;
    }
    std::scoped_lock lock{g_handle_mutex};
    const auto it = g_handles.find(value);
    return it == g_handles.end() ? nullptr : static_cast<Handle*>(it->second);
}

void DeleteHandle(u64 value) {
    Handle* object = nullptr;
    {
        std::scoped_lock lock{g_handle_mutex};
        const auto it = g_handles.find(value);
        if (it != g_handles.end()) {
            object = static_cast<Handle*>(it->second);
            g_handles.erase(it);
        }
    }
    if (object != nullptr) {
        if (object->kind == Handle::Kind::File && object->fd >= 0) {
            close(object->fd);
        }
        delete object;
    }
}

void FinishThread(ThreadState* state, u32 code) {
    if (state == nullptr) {
        return;
    }
    std::scoped_lock lock{state->mutex};
    state->exit_code = code;
    state->finished = true;
    state->cv.notify_all();
}

std::shared_ptr<ThreadState> LookupThread(u64 value) {
    std::scoped_lock lock{g_handle_mutex};
    const auto it = g_handles.find(value);
    if (it == g_handles.end()) {
        return {};
    }
    auto* object = static_cast<Handle*>(it->second);
    return object->kind == Handle::Kind::Thread ? object->thread : nullptr;
}

std::shared_ptr<EventState> LookupEvent(u64 value) {
    std::scoped_lock lock{g_handle_mutex};
    const auto it = g_handles.find(value);
    if (it == g_handles.end()) {
        return {};
    }
    auto* object = static_cast<Handle*>(it->second);
    return object->kind == Handle::Kind::Event ? object->event : nullptr;
}

int OpenWinFile(const std::string& path, u32 access, u32 disposition) {
    const std::string host = HostFromWinPath(path);
    int flags = O_RDWR;
    if ((access & 0x80000000U) != 0 && (access & 0x40000000U) == 0) {
        flags = O_RDONLY;
    }
    if (disposition == 2) {
        flags |= O_CREAT | O_TRUNC;
    } else if (disposition == 1) {
        flags |= O_CREAT | O_EXCL;
    } else if (disposition == 4) {
        flags |= O_CREAT;
    }
    return open(host.c_str(), flags, 0666);
}

std::mutex g_init_once_mutex;
std::unordered_map<void*, bool> g_init_once_state;

struct WinLock {
    std::mutex mutex;
};

struct WinCond {
    std::condition_variable condition;
};

WinLock* GetWinLock(void* storage) {
    static std::mutex map_mutex;
    static std::unordered_map<void*, WinLock*> locks;
    std::scoped_lock lock{map_mutex};
    if (storage == nullptr) {
        return nullptr;
    }
    auto it = locks.find(storage);
    if (it == locks.end()) {
        auto* created = new WinLock();
        locks.emplace(storage, created);
        return created;
    }
    return it->second;
}

WinCond* GetWinCond(void* storage) {
    static std::mutex map_mutex;
    static std::unordered_map<void*, WinCond*> conditions;
    std::scoped_lock lock{map_mutex};
    if (storage == nullptr) {
        return nullptr;
    }
    auto it = conditions.find(storage);
    if (it == conditions.end()) {
        auto* created = new WinCond();
        conditions.emplace(storage, created);
        return created;
    }
    return it->second;
}

void SetupThread(bool process_attach);

}

#define OV(name) extern "C" __attribute__((ms_abi)) u64 w_##name

OV(GetCurrentThreadId)(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (t_win_thread_id == 0) {
        t_win_thread_id = static_cast<u64>(syscall(SYS_gettid)) + 0x1000;
    }
    return t_win_thread_id;
}
OV(GetCurrentProcessId)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return static_cast<u64>(getpid());
}
OV(GetCurrentProcess)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ~0ULL;
}
OV(GetCurrentThread)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return ~1ULL;
}
OV(GetLastError)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return t_last_error;
}
OV(SetLastError)(u64 err, u64, u64, u64, u64, u64, u64, u64) {
    t_last_error = static_cast<u32>(err);
    return 0;
}
OV(GetProcessHeap)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return reinterpret_cast<u64>(g_process_heap);
}
OV(HeapAlloc)(u64 heap, u64 flags, u64 size, u64, u64, u64, u64, u64) {
    if (heap != reinterpret_cast<u64>(g_process_heap)) {
        return 0;
    }
    void* result = (flags & 8) != 0 ? calloc(1, size == 0 ? 1 : size) : malloc(size == 0 ? 1 : size);
    return reinterpret_cast<u64>(result);
}
OV(HeapFree)(u64 heap, u64, u64 ptr, u64, u64, u64, u64, u64) {
    if (heap == reinterpret_cast<u64>(g_process_heap) && ptr != 0) {
        free(reinterpret_cast<void*>(ptr));
    }
    return 1;
}
OV(HeapReAlloc)(u64 heap, u64, u64 ptr, u64 size, u64, u64, u64, u64) {
    if (heap != reinterpret_cast<u64>(g_process_heap)) {
        return 0;
    }
    return reinterpret_cast<u64>(realloc(reinterpret_cast<void*>(ptr), size == 0 ? 1 : size));
}
OV(HeapSize)(u64 heap, u64, u64 ptr, u64, u64, u64, u64, u64) {
    if (heap != reinterpret_cast<u64>(g_process_heap) || ptr == 0) {
        return static_cast<u64>(-1);
    }
    return malloc_usable_size(reinterpret_cast<void*>(ptr));
}
OV(HeapQueryInformation)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(VirtualProtect)(u64 addr, u64 size, u64 prot, u64 old_prot, u64, u64, u64, u64) {
    const u64 page = addr & ~u64{4095};
    const size_t length = ((addr + size) - page + 4095) & ~size_t{4095};
    int native_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    if (prot == 1 || prot == 2) {
        native_prot = PROT_READ | PROT_WRITE;
    }
    mprotect(reinterpret_cast<void*>(page), length, native_prot);
    if (old_prot != 0) {
        *reinterpret_cast<u32*>(old_prot) = 0x40;
    }
    return 1;
}
OV(DecodePointer)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    return ptr;
}
OV(EncodePointer)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    return ptr;
}
OV(FlsAlloc)(u64, u64, u64, u64, u64, u64, u64, u64) {
    static std::atomic<u64> next{0};
    return next.fetch_add(1);
}
OV(FlsSetValue)(u64 index, u64 value, u64, u64, u64, u64, u64, u64) {
    if (index < 512) {
        t_fls[index] = reinterpret_cast<void*>(value);
    }
    return 1;
}
OV(FlsGetValue)(u64 index, u64, u64, u64, u64, u64, u64, u64) {
    return index < 512 ? reinterpret_cast<u64>(t_fls[index]) : 0;
}
OV(FlsFree)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(IsDebuggerPresent)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(IsProcessorFeaturePresent)(u64 feature, u64, u64, u64, u64, u64, u64, u64) {
    return (feature == 6 || feature == 10 || feature == 17 || feature == 18 || feature == 19 ||
            feature == 21 || feature == 22 || feature == 23 || feature == 28)
               ? 1
               : 0;
}
OV(QueryPerformanceCounter)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *reinterpret_cast<s64*>(out) = static_cast<s64>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000 +
                                   static_cast<s64>(g_qpc_bias_us.load());
    return 1;
}
OV(QueryPerformanceFrequency)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    *reinterpret_cast<s64*>(out) = 1000000;
    return 1;
}
OV(GetSystemTimeAsFileTime)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    *reinterpret_cast<u64*>(out) =
        (static_cast<u64>(ts.tv_sec) + 11644473600ULL) * 10000000ULL + ts.tv_nsec / 100;
    return 0;
}
OV(GetSystemTimePreciseAsFileTime)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    *reinterpret_cast<u64*>(out) =
        (static_cast<u64>(ts.tv_sec) + 11644473600ULL) * 10000000ULL + ts.tv_nsec / 100;
    return 0;
}
OV(InitializeSListHead)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (ptr != 0) {
        std::memset(reinterpret_cast<void*>(ptr), 0, 16);
    }
    return 0;
}
OV(InterlockedFlushSList)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (ptr != 0) {
        std::memset(reinterpret_cast<void*>(ptr), 0, 16);
    }
    return 0;
}
OV(InitializeCriticalSectionEx)(u64 cs, u64, u64, u64, u64, u64, u64, u64) {
    if (cs != 0) {
        *reinterpret_cast<void**>(cs) = new std::recursive_mutex();
    }
    return 1;
}
OV(EnterCriticalSection)(u64 cs, u64, u64, u64, u64, u64, u64, u64) {
    if (cs != 0 && *reinterpret_cast<void**>(cs) != nullptr) {
        static_cast<std::recursive_mutex*>(*reinterpret_cast<void**>(cs))->lock();
    }
    return 0;
}
OV(LeaveCriticalSection)(u64 cs, u64, u64, u64, u64, u64, u64, u64) {
    if (cs != 0 && *reinterpret_cast<void**>(cs) != nullptr) {
        static_cast<std::recursive_mutex*>(*reinterpret_cast<void**>(cs))->unlock();
    }
    return 0;
}
OV(DeleteCriticalSection)(u64 cs, u64, u64, u64, u64, u64, u64, u64) {
    if (cs != 0 && *reinterpret_cast<void**>(cs) != nullptr) {
        delete static_cast<std::recursive_mutex*>(*reinterpret_cast<void**>(cs));
        *reinterpret_cast<void**>(cs) = nullptr;
    }
    return 0;
}
OV(AcquireSRWLockExclusive)(u64 storage, u64, u64, u64, u64, u64, u64, u64) {
    if (WinLock* lock = storage != 0 ? GetWinLock(reinterpret_cast<void*>(storage)) : nullptr) {
        lock->mutex.lock();
    }
    return 0;
}
OV(AcquireSRWLockShared)(u64 storage, u64, u64, u64, u64, u64, u64, u64) {
    if (WinLock* lock = storage != 0 ? GetWinLock(reinterpret_cast<void*>(storage)) : nullptr) {
        lock->mutex.lock();
    }
    return 0;
}
OV(ReleaseSRWLockExclusive)(u64 storage, u64, u64, u64, u64, u64, u64, u64) {
    if (WinLock* lock = storage != 0 ? GetWinLock(reinterpret_cast<void*>(storage)) : nullptr) {
        lock->mutex.unlock();
    }
    return 0;
}
OV(ReleaseSRWLockShared)(u64 storage, u64, u64, u64, u64, u64, u64, u64) {
    if (WinLock* lock = storage != 0 ? GetWinLock(reinterpret_cast<void*>(storage)) : nullptr) {
        lock->mutex.unlock();
    }
    return 0;
}
OV(TryAcquireSRWLockExclusive)(u64 storage, u64, u64, u64, u64, u64, u64, u64) {
    if (WinLock* lock = storage != 0 ? GetWinLock(reinterpret_cast<void*>(storage)) : nullptr) {
        return lock->mutex.try_lock() ? 1 : 0;
    }
    return 0;
}
OV(SleepConditionVariableSRW)(u64 condition_ptr, u64 lock_ptr, u64 timeout_ms, u64 flags, u64, u64, u64, u64) {
    WinLock* lock = lock_ptr != 0 ? GetWinLock(reinterpret_cast<void*>(lock_ptr)) : nullptr;
    WinCond* condition =
        condition_ptr != 0 ? GetWinCond(reinterpret_cast<void*>(condition_ptr)) : nullptr;
    if (lock == nullptr || condition == nullptr) {
        if (timeout_ms != 0 && timeout_ms != ~0ULL) {
            usleep(static_cast<useconds_t>(std::min<u64>(timeout_ms, 1000) * 1000));
        }
        return 1;
    }
    (void)flags;
    std::unique_lock<std::mutex> unique_lock(lock->mutex, std::adopt_lock);
    if (timeout_ms == ~0ULL) {
        condition->condition.wait(unique_lock);
    } else {
        condition->condition.wait_for(unique_lock, std::chrono::milliseconds(timeout_ms));
    }
    unique_lock.release();
    return 1;
}
OV(WakeConditionVariable)(u64 condition_ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (WinCond* condition =
            condition_ptr != 0 ? GetWinCond(reinterpret_cast<void*>(condition_ptr)) : nullptr) {
        condition->condition.notify_one();
    }
    return 0;
}
OV(WakeAllConditionVariable)(u64 condition_ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (WinCond* condition =
            condition_ptr != 0 ? GetWinCond(reinterpret_cast<void*>(condition_ptr)) : nullptr) {
        condition->condition.notify_all();
    }
    return 0;
}
OV(InitOnceBeginInitialize)(u64 once, u64 flags, u64 pending, u64 context, u64, u64, u64, u64) {
    std::scoped_lock lock{g_init_once_mutex};
    const bool done = once != 0 && g_init_once_state.contains(reinterpret_cast<void*>(once));
    if (pending != 0) {
        *reinterpret_cast<u32*>(pending) = done ? 0 : 1;
    }
    if (context != 0) {
        *reinterpret_cast<void**>(context) = nullptr;
    }
    (void)flags;
    return 1;
}
OV(InitOnceComplete)(u64 once, u64 flags, u64 context, u64, u64, u64, u64, u64) {
    std::scoped_lock lock{g_init_once_mutex};
    if (once != 0) {
        g_init_once_state[reinterpret_cast<void*>(once)] = true;
    }
    (void)flags;
    (void)context;
    return 1;
}
OV(CreateEventA)(u64, u64 manual_reset, u64 initial_state, u64, u64, u64, u64, u64) {
    auto state = std::make_shared<EventState>();
    state->manual_reset = manual_reset != 0;
    state->signaled = initial_state != 0;
    Handle handle;
    handle.kind = Handle::Kind::Event;
    handle.event = std::move(state);
    return NewHandle(std::move(handle));
}
OV(WaitForSingleObject)(u64 handle, u64 timeout, u64, u64, u64, u64, u64, u64) {
    constexpr u32 WAIT_TIMEOUT = 0x102;
    const u32 timeout_ms = static_cast<u32>(timeout);
    const bool infinite = timeout_ms == 0xFFFFFFFFU;
    if (auto thread = LookupThread(handle)) {
        std::unique_lock lock{thread->mutex};
        if (thread->finished) {
            return 0;
        }
        if (infinite) {
            thread->cv.wait(lock, [&] { return thread->finished; });
            return 0;
        }
        if (timeout_ms != 0 &&
            thread->cv.wait_for(lock, std::chrono::milliseconds{timeout_ms},
                                [&] { return thread->finished; })) {
            return 0;
        }
        return thread->finished ? 0 : WAIT_TIMEOUT;
    }
    if (auto event = LookupEvent(handle)) {
        std::unique_lock lock{event->mutex};
        const auto ready = [&] { return event->signaled; };
        bool signaled = event->signaled;
        if (!signaled && infinite) {
            event->cv.wait(lock, ready);
            signaled = true;
        } else if (!signaled && timeout_ms != 0) {
            signaled = event->cv.wait_for(lock, std::chrono::milliseconds{timeout_ms}, ready);
        }
        if (!signaled) {
            return WAIT_TIMEOUT;
        }
        if (!event->manual_reset) {
            event->signaled = false;
        }
        return 0;
    }
    return 0xFFFFFFFFU;
}
OV(WaitForSingleObjectEx)(u64 handle, u64 timeout, u64, u64, u64, u64, u64, u64) {
    return w_WaitForSingleObject(handle, timeout, 0, 0, 0, 0, 0, 0);
}
OV(CloseHandle)(u64 value, u64, u64, u64, u64, u64, u64, u64) {
    DeleteHandle(value);
    return 1;
}
OV(CreateThread)(u64, u64, u64 start, u64 param, u64, u64 tid, u64, u64) {
    using StartFn = u32 (__attribute__((ms_abi)) *)(void*);
    StartFn fn = reinterpret_cast<StartFn>(start);
    auto state = std::make_shared<ThreadState>();
    std::thread([fn, param, state]() {
        SetupThread(false);
        t_thread_state = state.get();
        u32 code = 0;
        if (fn != nullptr) {
            code = fn(reinterpret_cast<void*>(param));
        }
        FinishThread(state.get(), code);
        t_thread_state = nullptr;
    }).detach();
    if (tid != 0) {
        *reinterpret_cast<u32*>(tid) = 1;
    }
    Handle handle;
    handle.kind = Handle::Kind::Thread;
    handle.thread = std::move(state);
    return NewHandle(std::move(handle));
}
OV(GetExitCodeThread)(u64 handle, u64 out, u64, u64, u64, u64, u64, u64) {
    auto thread = LookupThread(handle);
    if (!thread) {
        return 0;
    }
    std::scoped_lock lock{thread->mutex};
    if (out != 0) {
        *reinterpret_cast<u32*>(out) = thread->finished ? thread->exit_code : 259;
    }
    return 1;
}
OV(Sleep)(u64 ms, u64, u64, u64, u64, u64, u64, u64) {
    usleep(static_cast<useconds_t>(ms * 1000));
    return 0;
}
OV(SetThreadPriority)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(DuplicateHandle)(u64, u64 source, u64, u64 target, u64, u64, u64, u64) {
    Handle* object = LookupHandle(source);
    if (object == nullptr) {
        return 0;
    }
    Handle copy = *object;
    if (copy.kind == Handle::Kind::File && object->fd >= 0) {
        copy.fd = dup(object->fd);
    }
    const u64 result = NewHandle(copy);
    if (target != 0) {
        *reinterpret_cast<u64*>(target) = result;
    }
    return 1;
}
OV(GetThreadTimes)(u64, u64 a, u64 b, u64 c, u64 d, u64, u64, u64) {
    for (u64 p : {a, b, c, d}) {
        if (p != 0) {
            *reinterpret_cast<u64*>(p) = 0;
        }
    }
    return 1;
}
OV(ExitProcess)(u64 code, u64, u64, u64, u64, u64, u64, u64) {
    _exit(static_cast<int>(code));
}
OV(ExitThread)(u64 code, u64, u64, u64, u64, u64, u64, u64) {
    FinishThread(t_thread_state, static_cast<u32>(code));
    t_thread_state = nullptr;
    pthread_exit(reinterpret_cast<void*>(code));
}
OV(TerminateProcess)(u64, u64 code, u64, u64, u64, u64, u64, u64) {
    _exit(static_cast<int>(code));
}
OV(FreeLibraryAndExitThread)(u64, u64, u64, u64, u64, u64, u64, u64) {
    FinishThread(t_thread_state, 0);
    t_thread_state = nullptr;
    pthread_exit(nullptr);
}
OV(DebugBreak)(u64, u64, u64, u64, u64, u64, u64, u64) {
    LOG_WARNING(Render_Vulkan, "Apex NR requested a debug break");
    return 0;
}
OV(AddVectoredExceptionHandler)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0x1234;
}
OV(SetUnhandledExceptionFilter)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(UnhandledExceptionFilter)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(RaiseException)(u64 code, u64, u64, u64, u64, u64, u64, u64) {
    LOG_ERROR(Render_Vulkan, "Apex NR raised exception {:#x}", code);
    return 0;
}
OV(RtlCaptureContext)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(RtlLookupFunctionEntry)(u64, u64 base, u64, u64, u64, u64, u64, u64) {
    if (base != 0) {
        *reinterpret_cast<u64*>(base) = 0;
    }
    return 0;
}
OV(RtlPcToFileHeader)(u64, u64 base, u64, u64, u64, u64, u64, u64) {
    if (base != 0) {
        *reinterpret_cast<u64*>(base) = 0;
    }
    return 0;
}
OV(RtlUnwind)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(RtlUnwindEx)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(RtlVirtualUnwind)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetModuleHandleA)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return g_image.base;
    }
    return 0x7ff000000000ULL;
}
OV(GetModuleHandleW)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    return name != 0 ? 0x7ff000000000ULL : g_image.base;
}
OV(GetModuleHandleExA)(u64 flags, u64 name, u64 out, u64, u64, u64, u64, u64) {
    if (out != 0) {
        if ((flags & 4) != 0) {
            const u64 addr = name & ~u64{3};
            *reinterpret_cast<u64*>(out) = (addr >= g_image.base && addr < g_image.base + 0x388000ULL)
                                               ? g_image.base
                                               : g_image.base;
        } else {
            *reinterpret_cast<u64*>(out) = g_image.base;
        }
    }
    return 1;
}
OV(GetModuleHandleExW)(u64 flags, u64 name, u64 out, u64, u64, u64, u64, u64) {
    return w_GetModuleHandleExA(flags, name, out, 0, 0, 0, 0, 0);
}
OV(GetModuleFileNameW)(u64, u64 buffer, u64 size, u64, u64, u64, u64, u64) {
    const std::u16string path = Utf8ToUtf16(g_image.dll_win_path.c_str());
    const size_t count = std::min<size_t>(path.size(), size == 0 ? 0 : size - 1);
    if (buffer != 0 && size != 0) {
        std::memcpy(reinterpret_cast<void*>(buffer), path.data(), count * 2);
        reinterpret_cast<u16*>(buffer)[count] = 0;
    }
    return count;
}

u64 ResolveOptionalImport(const char* name);

extern "C" __attribute__((ms_abi)) u64 w_GetProcAddress(u64, u64 name, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return 0;
    }
    const char* text = reinterpret_cast<const char*>(name);
    const auto it = g_image.exports.find(text);
    if (it != g_image.exports.end()) {
        return it->second;
    }
    const auto imported = g_image.import_names.find(text);
    if (imported != g_image.import_names.end()) {
        return imported->second;
    }
    if (const u64 optional = ResolveOptionalImport(text); optional != 0) {
        return optional;
    }
    return ResolveVulkan(text, 0, false);
}

OV(LoadLibraryA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0x7ff000000000ULL;
}
OV(LoadLibraryW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0x7ff000000000ULL;
}
OV(LoadLibraryExW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0x7ff000000000ULL;
}
OV(FreeLibrary)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}

extern "C" __attribute__((ms_abi)) u64 w_GetModuleFileNameA(u64, u64 buffer, u64 size, u64, u64, u64, u64, u64) {
    const std::string& path = g_image.dll_win_path;
    const size_t count = std::min<size_t>(path.size(), size == 0 ? 0 : size - 1);
    if (buffer != 0 && size != 0) {
        std::memcpy(reinterpret_cast<void*>(buffer), path.c_str(), count);
        reinterpret_cast<char*>(buffer)[count] = 0;
    }
    return count;
}

extern "C" __attribute__((ms_abi)) u64 w_CreateFileW(const u16* name, u32 access, u32, void*, u32 disposition, u32, void*) {
    if (name == nullptr) {
        return static_cast<u64>(-1);
    }
    const std::string path = Utf16ToUtf8(name);
    const int fd = OpenWinFile(path, access, disposition);
    if (fd < 0) {
        t_last_error = errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED;
        return static_cast<u64>(-1);
    }
    return NewHandle({Handle::Kind::File, fd, nullptr, path, 0});
}

extern "C" __attribute__((ms_abi)) u64 w_CreateFileA(const char* name, u32 access, u32, void*, u32 disposition, u32, void*) {
    if (name == nullptr) {
        return static_cast<u64>(-1);
    }
    const std::string path = name;
    const int fd = OpenWinFile(path, access, disposition);
    if (fd < 0) {
        t_last_error = errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED;
        return static_cast<u64>(-1);
    }
    return NewHandle({Handle::Kind::File, fd, nullptr, path, 0});
}

extern "C" __attribute__((ms_abi)) u64 w_ReadFile(u64 handle, void* buffer, u32 size, u32* out, void*) {
    if (handle == 0) {
        const ssize_t read_count = read(0, buffer, size);
        if (out != nullptr) {
            *out = read_count > 0 ? static_cast<u32>(read_count) : 0;
        }
        return read_count >= 0 ? 1 : 0;
    }
    Handle* object = LookupHandle(handle);
    if (object == nullptr || object->kind != Handle::Kind::File) {
        return 0;
    }
    const ssize_t read_count = read(object->fd, buffer, size);
    if (read_count < 0) {
        return 0;
    }
    if (out != nullptr) {
        *out = static_cast<u32>(read_count);
    }
    return 1;
}

extern "C" __attribute__((ms_abi)) u64 w_WriteFile(u64 handle, const void* buffer, u32 size, u32* out, void*) {
    if (handle == 1 || handle == 2) {
        const ssize_t written = write(static_cast<int>(handle), buffer, size);
        if (out != nullptr) {
            *out = written < 0 ? 0 : static_cast<u32>(written);
        }
        return written >= 0 ? 1 : 0;
    }
    Handle* object = LookupHandle(handle);
    if (object == nullptr || object->kind != Handle::Kind::File) {
        return 0;
    }
    const ssize_t written = write(object->fd, buffer, size);
    if (written < 0) {
        return 0;
    }
    if (out != nullptr) {
        *out = static_cast<u32>(written);
    }
    return 1;
}

OV(FlushFileBuffers)(u64 handle, u64, u64, u64, u64, u64, u64, u64) {
    if (Handle* object = LookupHandle(handle); object != nullptr && object->fd >= 0) {
        fsync(object->fd);
    }
    return 1;
}
OV(GetFileSizeEx)(u64 handle, u64 out, u64, u64, u64, u64, u64, u64) {
    Handle* object = LookupHandle(handle);
    if (object == nullptr) {
        return 0;
    }
    struct stat st {};
    if (fstat(object->fd, &st) < 0) {
        return 0;
    }
    if (out != 0) {
        *reinterpret_cast<s64*>(out) = st.st_size;
    }
    return 1;
}
OV(SetFilePointerEx)(u64 handle, u64 distance, u64 new_pos, u64 method, u64, u64, u64, u64) {
    Handle* object = LookupHandle(handle);
    if (object == nullptr) {
        return 0;
    }
    const off_t pos = lseek(object->fd, static_cast<off_t>(distance), static_cast<int>(method));
    if (pos < 0) {
        return 0;
    }
    if (new_pos != 0) {
        *reinterpret_cast<u64*>(new_pos) = static_cast<u64>(pos);
    }
    return 1;
}
OV(SetEndOfFile)(u64 handle, u64, u64, u64, u64, u64, u64, u64) {
    Handle* object = LookupHandle(handle);
    return object != nullptr && ftruncate(object->fd, lseek(object->fd, 0, SEEK_CUR)) == 0;
}
OV(GetFileType)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(GetFileAttributesA)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return 0xFFFFFFFF;
    }
    const std::string host = HostFromWinPath(reinterpret_cast<const char*>(name));
    struct stat st {};
    if (stat(host.c_str(), &st) < 0) {
        return 0xFFFFFFFF;
    }
    return S_ISDIR(st.st_mode) ? 0x10 : 0x80;
}
OV(GetFileAttributesW)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return 0xFFFFFFFF;
    }
    const std::string host = HostFromWinPath(Utf16ToUtf8(reinterpret_cast<const u16*>(name)));
    struct stat st {};
    if (stat(host.c_str(), &st) < 0) {
        return 0xFFFFFFFF;
    }
    return S_ISDIR(st.st_mode) ? 0x10 : 0x80;
}
OV(CreateDirectoryA)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return 0;
    }
    std::error_code ec;
    std::filesystem::create_directories(HostFromWinPath(reinterpret_cast<const char*>(name)), ec);
    return ec ? 0 : 1;
}
OV(CreateDirectoryW)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    if (name == 0) {
        return 0;
    }
    std::error_code ec;
    std::filesystem::create_directories(
        HostFromWinPath(Utf16ToUtf8(reinterpret_cast<const u16*>(name))), ec);
    return ec ? 0 : 1;
}
extern "C" __attribute__((ms_abi)) u64 w_FindFirstFileExW(const u16* name, u32, void* out, u32, void*, u32) {
    if (name == nullptr) {
        return static_cast<u64>(-1);
    }
    const std::string pattern = Utf16ToUtf8(name);
    const std::string host = HostFromWinPath(pattern);
    const size_t slash = host.find_last_of('/');
    const std::string directory = slash == std::string::npos ? "." : host.substr(0, slash);
    const std::string base = slash == std::string::npos ? host : host.substr(slash + 1);
    std::vector<std::string> names;
    std::error_code ec;
    if (base == "*" || base == "*.*") {
        for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
            names.push_back(entry.path().filename().string());
        }
    } else if (std::filesystem::exists(host, ec)) {
        names.push_back(base);
    }
    if (names.empty()) {
        t_last_error = ERROR_FILE_NOT_FOUND;
        return static_cast<u64>(-1);
    }
    if (out != nullptr) {
        std::memset(out, 0, 592);
        const std::string& first = names.front();
        const std::u16string wide = Utf8ToUtf16(first.c_str());
        const size_t count = std::min<size_t>(wide.size(), 259);
        auto* data = reinterpret_cast<u16*>(reinterpret_cast<u8*>(out) + 44);
        std::memcpy(data, wide.data(), count * 2);
        data[count] = 0;
    }
    return reinterpret_cast<u64>(new FindState{std::move(names), 0, pattern});
}
extern "C" __attribute__((ms_abi)) u64 w_FindNextFileW(u64 handle, void* out, u64, u64, u64, u64, u64, u64) {
    auto* state = reinterpret_cast<FindState*>(handle);
    if (state == nullptr || state->index >= state->names.size()) {
        t_last_error = 18;
        return 0;
    }
    if (out != nullptr) {
        std::memset(out, 0, 592);
        const std::string& entry = state->names[state->index++];
        const std::u16string wide = Utf8ToUtf16(entry.c_str());
        const size_t count = std::min<size_t>(wide.size(), 259);
        auto* data = reinterpret_cast<u16*>(reinterpret_cast<u8*>(out) + 44);
        std::memcpy(data, wide.data(), count * 2);
        data[count] = 0;
    }
    return 1;
}
OV(FindClose)(u64 handle, u64, u64, u64, u64, u64, u64, u64) {
    delete reinterpret_cast<FindState*>(handle);
    return 1;
}
OV(DeleteFileA)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    return unlink(HostFromWinPath(reinterpret_cast<const char*>(name)).c_str()) == 0 ? 1 : 0;
}
OV(RemoveDirectoryA)(u64 name, u64, u64, u64, u64, u64, u64, u64) {
    return rmdir(HostFromWinPath(reinterpret_cast<const char*>(name)).c_str()) == 0 ? 1 : 0;
}
OV(GetTempPathW)(u64 size, u64 buffer, u64, u64, u64, u64, u64, u64) {
    const std::u16string temp = u"/tmp/";
    const size_t count = std::min<size_t>(temp.size(), size == 0 ? 0 : size - 1);
    if (buffer != 0 && size != 0) {
        std::memcpy(reinterpret_cast<void*>(buffer), temp.data(), count * 2);
        reinterpret_cast<u16*>(buffer)[count] = 0;
    }
    return temp.size();
}
OV(GetSystemDirectoryW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetShortPathNameW)(u64 name, u64 buffer, u64 size, u64, u64, u64, u64, u64) {
    const std::u16string wide = Utf8ToUtf16(Utf16ToUtf8(reinterpret_cast<const u16*>(name)).c_str());
    const size_t count = std::min<size_t>(wide.size(), size == 0 ? 0 : size - 1);
    if (buffer != 0 && size != 0) {
        std::memcpy(reinterpret_cast<void*>(buffer), wide.data(), count * 2);
        reinterpret_cast<u16*>(buffer)[count] = 0;
    }
    return wide.size();
}
OV(CopyFileW)(u64 source, u64 dest, u64, u64, u64, u64, u64, u64) {
    std::error_code ec;
    std::filesystem::copy_file(HostFromWinPath(Utf16ToUtf8(reinterpret_cast<const u16*>(source))),
                               HostFromWinPath(Utf16ToUtf8(reinterpret_cast<const u16*>(dest))),
                               std::filesystem::copy_options::overwrite_existing, ec);
    return ec ? 0 : 1;
}
OV(MoveFileExA)(u64 source, u64 dest, u64, u64, u64, u64, u64, u64) {
    std::error_code ec;
    std::filesystem::rename(HostFromWinPath(reinterpret_cast<const char*>(source)),
                            HostFromWinPath(reinterpret_cast<const char*>(dest)), ec);
    return ec ? 0 : 1;
}
OV(GetDiskFreeSpaceExA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(GetACP)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 65001;
}
OV(GetOEMCP)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 65001;
}
OV(IsValidCodePage)(u64 cp, u64, u64, u64, u64, u64, u64, u64) {
    return (cp == 65001 || cp == 1252 || cp == 437 || cp == 0) ? 1 : 0;
}
OV(GetCPInfo)(u64, u64 info, u64, u64, u64, u64, u64, u64) {
    if (info != 0) {
        std::memset(reinterpret_cast<void*>(info), 0, 20);
        *reinterpret_cast<u32*>(info) = 1;
        *reinterpret_cast<u32*>(info + 4) = '?';
    }
    return 1;
}
extern "C" __attribute__((ms_abi)) u64 w_MultiByteToWideChar(u32, u32, const char* src, s32 srclen, u16* dst, s32 dstlen) {
    const bool nul = srclen == -1;
    const size_t count = nul ? std::strlen(src) + 1 : static_cast<size_t>(static_cast<u32>(srclen));
    const std::u16string wide = Utf8ToUtf16(src, count);
    const size_t out_count = wide.size() + (nul ? 1 : 0);
    if (dst != nullptr && dstlen > 0) {
        const size_t copy = std::min<size_t>(out_count, static_cast<size_t>(dstlen));
        std::memcpy(dst, wide.data(), std::min<size_t>(wide.size(), copy) * 2);
        if (nul && copy > wide.size()) {
            dst[wide.size()] = 0;
        }
    }
    return out_count;
}
extern "C" __attribute__((ms_abi)) u64 w_WideCharToMultiByte(u32, u32, const u16* src, s32 srclen, char* dst, s32 dstlen, void*, void*) {
    const bool nul = srclen == -1;
    const size_t count = nul ? 0 : static_cast<size_t>(static_cast<u32>(srclen));
    const std::string narrow = Utf16ToUtf8(src, nul ? static_cast<size_t>(-1) : count);
    const size_t out_count = narrow.size() + (nul ? 1 : 0);
    if (dst != nullptr && dstlen > 0) {
        const size_t copy = std::min<size_t>(out_count, static_cast<size_t>(dstlen));
        std::memcpy(dst, narrow.data(), std::min<size_t>(narrow.size(), copy));
        if (nul && copy > narrow.size()) {
            dst[narrow.size()] = 0;
        }
    }
    return out_count;
}
OV(CompareStringW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 2;
}
OV(LCMapStringW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(LCMapStringEx)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetStringTypeW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(EnumSystemLocalesW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(IsValidLocale)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(GetLocaleInfoW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetLocaleInfoEx)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetUserDefaultLCID)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0x409;
}
OV(GetDateFormatW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetTimeFormatW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetTimeZoneInformation)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    if (out != 0) {
        std::memset(reinterpret_cast<void*>(out), 0, 172);
    }
    return 0;
}
OV(AreFileApisANSI)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(GetCommandLineA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    static const char* const command = "nvngx_dlssg";
    return reinterpret_cast<u64>(command);
}
OV(GetCommandLineW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    static const std::u16string command = u"nvngx_dlssg";
    return reinterpret_cast<u64>(command.c_str());
}
OV(GetEnvironmentStringsW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    static u16* env = nullptr;
    if (env == nullptr) {
        env = static_cast<u16*>(calloc(2, 2));
    }
    return reinterpret_cast<u64>(env);
}
OV(FreeEnvironmentStringsW)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (ptr != 0) {
        free(reinterpret_cast<void*>(ptr));
    }
    return 1;
}
OV(GetEnvironmentVariableA)(u64 name, u64 buffer, u64 size, u64, u64, u64, u64, u64) {
    const char* value = getenv(reinterpret_cast<const char*>(name));
    if (value == nullptr) {
        return 0;
    }
    const size_t length = std::strlen(value);
    if (buffer != 0 && size != 0) {
        const size_t count = std::min<size_t>(length, size - 1);
        std::memcpy(reinterpret_cast<void*>(buffer), value, count);
        reinterpret_cast<char*>(buffer)[count] = 0;
    }
    return length;
}
OV(SetEnvironmentVariableW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(GetStartupInfoW)(u64 out, u64, u64, u64, u64, u64, u64, u64) {
    if (out != 0) {
        std::memset(reinterpret_cast<void*>(out), 0, 104);
        *reinterpret_cast<u32*>(out) = 104;
    }
    return 0;
}
OV(GetStdHandle)(u64 index, u64, u64, u64, u64, u64, u64, u64) {
    if (index == static_cast<u64>(-10)) {
        return 0;
    }
    if (index == static_cast<u64>(-11)) {
        return 1;
    }
    return 2;
}
OV(GetConsoleMode)(u64, u64 out, u64, u64, u64, u64, u64, u64) {
    if (out != 0) {
        *reinterpret_cast<u32*>(out) = 0;
    }
    return 1;
}
OV(GetConsoleOutputCP)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 65001;
}
OV(GetConsoleScreenBufferInfo)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(SetConsoleMode)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(SetConsoleCtrlHandler)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(SetConsoleTextAttribute)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(SetStdHandle)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 1;
}
OV(WriteConsoleA)(u64, u64 buffer, u64 count, u64 out, u64, u64, u64, u64) {
    if (buffer != 0) {
        (void)write(2, reinterpret_cast<const void*>(buffer), count);
    }
    if (out != 0) {
        *reinterpret_cast<u32*>(out) = static_cast<u32>(count);
    }
    return 1;
}
OV(WriteConsoleW)(u64, u64 buffer, u64 count, u64 out, u64, u64, u64, u64) {
    if (buffer != 0) {
        const std::string text = Utf16ToUtf8(reinterpret_cast<const u16*>(buffer), count);
        (void)write(2, text.data(), text.size());
    }
    if (out != 0) {
        *reinterpret_cast<u32*>(out) = static_cast<u32>(count);
    }
    return 1;
}
OV(ReadConsoleW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(OutputDebugStringA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(FormatMessageA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetLogicalProcessorInformationEx)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetTempPathA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(FindFirstFileA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return static_cast<u64>(-1);
}
OV(FindNextFileA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(FindResourceW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(LoadResource)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(LockResource)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(SizeofResource)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(LocalFree)(u64 ptr, u64, u64, u64, u64, u64, u64, u64) {
    if (ptr != 0) {
        free(reinterpret_cast<void*>(ptr));
    }
    return 0;
}
OV(CreateToolhelp32Snapshot)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return static_cast<u64>(-1);
}
OV(K32EnumProcessModules)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(Module32FirstW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(Module32NextW)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetAsyncKeyState)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(GetKeyNameTextA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}
OV(MapVirtualKeyA)(u64, u64, u64, u64, u64, u64, u64, u64) {
    return 0;
}


struct ImportEntry { const char* name; u64 fn; };
static ImportEntry g_import_table[] = {
    {"GetAsyncKeyState", reinterpret_cast<u64>(&w_GetAsyncKeyState)},
    {"GetKeyNameTextA", reinterpret_cast<u64>(&w_GetKeyNameTextA)},
    {"MapVirtualKeyA", reinterpret_cast<u64>(&w_MapVirtualKeyA)},
    {"AcquireSRWLockExclusive", reinterpret_cast<u64>(&w_AcquireSRWLockExclusive)},
    {"AcquireSRWLockShared", reinterpret_cast<u64>(&w_AcquireSRWLockShared)},
    {"AddVectoredExceptionHandler", reinterpret_cast<u64>(&w_AddVectoredExceptionHandler)},
    {"AreFileApisANSI", reinterpret_cast<u64>(&w_AreFileApisANSI)},
    {"CloseHandle", reinterpret_cast<u64>(&w_CloseHandle)},
    {"CompareStringW", reinterpret_cast<u64>(&w_CompareStringW)},
    {"CopyFileW", reinterpret_cast<u64>(&w_CopyFileW)},
    {"CreateDirectoryA", reinterpret_cast<u64>(&w_CreateDirectoryA)},
    {"CreateDirectoryW", reinterpret_cast<u64>(&w_CreateDirectoryW)},
    {"CreateEventA", reinterpret_cast<u64>(&w_CreateEventA)},
    {"CreateFileA", reinterpret_cast<u64>(&w_CreateFileA)},
    {"CreateFileW", reinterpret_cast<u64>(&w_CreateFileW)},
    {"CreateThread", reinterpret_cast<u64>(&w_CreateThread)},
    {"CreateToolhelp32Snapshot", reinterpret_cast<u64>(&w_CreateToolhelp32Snapshot)},
    {"DebugBreak", reinterpret_cast<u64>(&w_DebugBreak)},
    {"DecodePointer", reinterpret_cast<u64>(&w_DecodePointer)},
    {"DeleteCriticalSection", reinterpret_cast<u64>(&w_DeleteCriticalSection)},
    {"DeleteFileA", reinterpret_cast<u64>(&w_DeleteFileA)},
    {"DuplicateHandle", reinterpret_cast<u64>(&w_DuplicateHandle)},
    {"EncodePointer", reinterpret_cast<u64>(&w_EncodePointer)},
    {"EnterCriticalSection", reinterpret_cast<u64>(&w_EnterCriticalSection)},
    {"EnumSystemLocalesW", reinterpret_cast<u64>(&w_EnumSystemLocalesW)},
    {"ExitProcess", reinterpret_cast<u64>(&w_ExitProcess)},
    {"ExitThread", reinterpret_cast<u64>(&w_ExitThread)},
    {"FindClose", reinterpret_cast<u64>(&w_FindClose)},
    {"FindFirstFileA", reinterpret_cast<u64>(&w_FindFirstFileA)},
    {"FindFirstFileExW", reinterpret_cast<u64>(&w_FindFirstFileExW)},
    {"FindNextFileA", reinterpret_cast<u64>(&w_FindNextFileA)},
    {"FindNextFileW", reinterpret_cast<u64>(&w_FindNextFileW)},
    {"FindResourceW", reinterpret_cast<u64>(&w_FindResourceW)},
    {"FlsAlloc", reinterpret_cast<u64>(&w_FlsAlloc)},
    {"FlsFree", reinterpret_cast<u64>(&w_FlsFree)},
    {"FlsGetValue", reinterpret_cast<u64>(&w_FlsGetValue)},
    {"FlsSetValue", reinterpret_cast<u64>(&w_FlsSetValue)},
    {"FlushFileBuffers", reinterpret_cast<u64>(&w_FlushFileBuffers)},
    {"FormatMessageA", reinterpret_cast<u64>(&w_FormatMessageA)},
    {"FreeEnvironmentStringsW", reinterpret_cast<u64>(&w_FreeEnvironmentStringsW)},
    {"FreeLibrary", reinterpret_cast<u64>(&w_FreeLibrary)},
    {"FreeLibraryAndExitThread", reinterpret_cast<u64>(&w_FreeLibraryAndExitThread)},
    {"GetACP", reinterpret_cast<u64>(&w_GetACP)},
    {"GetCPInfo", reinterpret_cast<u64>(&w_GetCPInfo)},
    {"GetCommandLineA", reinterpret_cast<u64>(&w_GetCommandLineA)},
    {"GetCommandLineW", reinterpret_cast<u64>(&w_GetCommandLineW)},
    {"GetConsoleMode", reinterpret_cast<u64>(&w_GetConsoleMode)},
    {"GetConsoleOutputCP", reinterpret_cast<u64>(&w_GetConsoleOutputCP)},
    {"GetConsoleScreenBufferInfo", reinterpret_cast<u64>(&w_GetConsoleScreenBufferInfo)},
    {"GetCurrentProcess", reinterpret_cast<u64>(&w_GetCurrentProcess)},
    {"GetCurrentProcessId", reinterpret_cast<u64>(&w_GetCurrentProcessId)},
    {"GetCurrentThread", reinterpret_cast<u64>(&w_GetCurrentThread)},
    {"GetCurrentThreadId", reinterpret_cast<u64>(&w_GetCurrentThreadId)},
    {"GetDateFormatW", reinterpret_cast<u64>(&w_GetDateFormatW)},
    {"GetDiskFreeSpaceExA", reinterpret_cast<u64>(&w_GetDiskFreeSpaceExA)},
    {"GetEnvironmentStringsW", reinterpret_cast<u64>(&w_GetEnvironmentStringsW)},
    {"GetEnvironmentVariableA", reinterpret_cast<u64>(&w_GetEnvironmentVariableA)},
    {"GetExitCodeThread", reinterpret_cast<u64>(&w_GetExitCodeThread)},
    {"GetFileAttributesA", reinterpret_cast<u64>(&w_GetFileAttributesA)},
    {"GetFileAttributesW", reinterpret_cast<u64>(&w_GetFileAttributesW)},
    {"GetFileSizeEx", reinterpret_cast<u64>(&w_GetFileSizeEx)},
    {"GetFileType", reinterpret_cast<u64>(&w_GetFileType)},
    {"GetLastError", reinterpret_cast<u64>(&w_GetLastError)},
    {"GetLocaleInfoEx", reinterpret_cast<u64>(&w_GetLocaleInfoEx)},
    {"GetLocaleInfoW", reinterpret_cast<u64>(&w_GetLocaleInfoW)},
    {"GetLogicalProcessorInformationEx", reinterpret_cast<u64>(&w_GetLogicalProcessorInformationEx)},
    {"GetModuleFileNameA", reinterpret_cast<u64>(&w_GetModuleFileNameA)},
    {"GetModuleFileNameW", reinterpret_cast<u64>(&w_GetModuleFileNameW)},
    {"GetModuleHandleA", reinterpret_cast<u64>(&w_GetModuleHandleA)},
    {"GetModuleHandleExA", reinterpret_cast<u64>(&w_GetModuleHandleExA)},
    {"GetModuleHandleExW", reinterpret_cast<u64>(&w_GetModuleHandleExW)},
    {"GetModuleHandleW", reinterpret_cast<u64>(&w_GetModuleHandleW)},
    {"GetOEMCP", reinterpret_cast<u64>(&w_GetOEMCP)},
    {"GetProcAddress", reinterpret_cast<u64>(&w_GetProcAddress)},
    {"GetProcessHeap", reinterpret_cast<u64>(&w_GetProcessHeap)},
    {"GetShortPathNameW", reinterpret_cast<u64>(&w_GetShortPathNameW)},
    {"GetStartupInfoW", reinterpret_cast<u64>(&w_GetStartupInfoW)},
    {"GetStdHandle", reinterpret_cast<u64>(&w_GetStdHandle)},
    {"GetStringTypeW", reinterpret_cast<u64>(&w_GetStringTypeW)},
    {"GetSystemDirectoryW", reinterpret_cast<u64>(&w_GetSystemDirectoryW)},
    {"GetSystemTimeAsFileTime", reinterpret_cast<u64>(&w_GetSystemTimeAsFileTime)},
    {"GetSystemTimePreciseAsFileTime", reinterpret_cast<u64>(&w_GetSystemTimePreciseAsFileTime)},
    {"GetTempPathW", reinterpret_cast<u64>(&w_GetTempPathW)},
    {"GetThreadTimes", reinterpret_cast<u64>(&w_GetThreadTimes)},
    {"GetTimeFormatW", reinterpret_cast<u64>(&w_GetTimeFormatW)},
    {"GetTimeZoneInformation", reinterpret_cast<u64>(&w_GetTimeZoneInformation)},
    {"GetUserDefaultLCID", reinterpret_cast<u64>(&w_GetUserDefaultLCID)},
    {"HeapAlloc", reinterpret_cast<u64>(&w_HeapAlloc)},
    {"HeapFree", reinterpret_cast<u64>(&w_HeapFree)},
    {"HeapQueryInformation", reinterpret_cast<u64>(&w_HeapQueryInformation)},
    {"HeapReAlloc", reinterpret_cast<u64>(&w_HeapReAlloc)},
    {"HeapSize", reinterpret_cast<u64>(&w_HeapSize)},
    {"InitOnceBeginInitialize", reinterpret_cast<u64>(&w_InitOnceBeginInitialize)},
    {"InitOnceComplete", reinterpret_cast<u64>(&w_InitOnceComplete)},
    {"InitializeCriticalSectionEx", reinterpret_cast<u64>(&w_InitializeCriticalSectionEx)},
    {"InitializeSListHead", reinterpret_cast<u64>(&w_InitializeSListHead)},
    {"InterlockedFlushSList", reinterpret_cast<u64>(&w_InterlockedFlushSList)},
    {"IsDebuggerPresent", reinterpret_cast<u64>(&w_IsDebuggerPresent)},
    {"IsProcessorFeaturePresent", reinterpret_cast<u64>(&w_IsProcessorFeaturePresent)},
    {"IsValidCodePage", reinterpret_cast<u64>(&w_IsValidCodePage)},
    {"IsValidLocale", reinterpret_cast<u64>(&w_IsValidLocale)},
    {"K32EnumProcessModules", reinterpret_cast<u64>(&w_K32EnumProcessModules)},
    {"LCMapStringEx", reinterpret_cast<u64>(&w_LCMapStringEx)},
    {"LCMapStringW", reinterpret_cast<u64>(&w_LCMapStringW)},
    {"LeaveCriticalSection", reinterpret_cast<u64>(&w_LeaveCriticalSection)},
    {"LoadLibraryA", reinterpret_cast<u64>(&w_LoadLibraryA)},
    {"LoadLibraryExW", reinterpret_cast<u64>(&w_LoadLibraryExW)},
    {"LoadLibraryW", reinterpret_cast<u64>(&w_LoadLibraryW)},
    {"LoadResource", reinterpret_cast<u64>(&w_LoadResource)},
    {"LocalFree", reinterpret_cast<u64>(&w_LocalFree)},
    {"LockResource", reinterpret_cast<u64>(&w_LockResource)},
    {"Module32FirstW", reinterpret_cast<u64>(&w_Module32FirstW)},
    {"Module32NextW", reinterpret_cast<u64>(&w_Module32NextW)},
    {"MoveFileExA", reinterpret_cast<u64>(&w_MoveFileExA)},
    {"MultiByteToWideChar", reinterpret_cast<u64>(&w_MultiByteToWideChar)},
    {"OutputDebugStringA", reinterpret_cast<u64>(&w_OutputDebugStringA)},
    {"QueryPerformanceCounter", reinterpret_cast<u64>(&w_QueryPerformanceCounter)},
    {"QueryPerformanceFrequency", reinterpret_cast<u64>(&w_QueryPerformanceFrequency)},
    {"RaiseException", reinterpret_cast<u64>(&w_RaiseException)},
    {"ReadConsoleW", reinterpret_cast<u64>(&w_ReadConsoleW)},
    {"ReadFile", reinterpret_cast<u64>(&w_ReadFile)},
    {"ReleaseSRWLockExclusive", reinterpret_cast<u64>(&w_ReleaseSRWLockExclusive)},
    {"ReleaseSRWLockShared", reinterpret_cast<u64>(&w_ReleaseSRWLockShared)},
    {"RemoveDirectoryA", reinterpret_cast<u64>(&w_RemoveDirectoryA)},
    {"RtlCaptureContext", reinterpret_cast<u64>(&w_RtlCaptureContext)},
    {"RtlLookupFunctionEntry", reinterpret_cast<u64>(&w_RtlLookupFunctionEntry)},
    {"RtlPcToFileHeader", reinterpret_cast<u64>(&w_RtlPcToFileHeader)},
    {"RtlUnwind", reinterpret_cast<u64>(&w_RtlUnwind)},
    {"RtlUnwindEx", reinterpret_cast<u64>(&w_RtlUnwindEx)},
    {"RtlVirtualUnwind", reinterpret_cast<u64>(&w_RtlVirtualUnwind)},
    {"SetConsoleCtrlHandler", reinterpret_cast<u64>(&w_SetConsoleCtrlHandler)},
    {"SetConsoleTextAttribute", reinterpret_cast<u64>(&w_SetConsoleTextAttribute)},
    {"SetEndOfFile", reinterpret_cast<u64>(&w_SetEndOfFile)},
    {"SetEnvironmentVariableW", reinterpret_cast<u64>(&w_SetEnvironmentVariableW)},
    {"SetFilePointerEx", reinterpret_cast<u64>(&w_SetFilePointerEx)},
    {"SetLastError", reinterpret_cast<u64>(&w_SetLastError)},
    {"SetStdHandle", reinterpret_cast<u64>(&w_SetStdHandle)},
    {"SetThreadPriority", reinterpret_cast<u64>(&w_SetThreadPriority)},
    {"SetUnhandledExceptionFilter", reinterpret_cast<u64>(&w_SetUnhandledExceptionFilter)},
    {"SizeofResource", reinterpret_cast<u64>(&w_SizeofResource)},
    {"Sleep", reinterpret_cast<u64>(&w_Sleep)},
    {"SleepConditionVariableSRW", reinterpret_cast<u64>(&w_SleepConditionVariableSRW)},
    {"TerminateProcess", reinterpret_cast<u64>(&w_TerminateProcess)},
    {"TryAcquireSRWLockExclusive", reinterpret_cast<u64>(&w_TryAcquireSRWLockExclusive)},
    {"UnhandledExceptionFilter", reinterpret_cast<u64>(&w_UnhandledExceptionFilter)},
    {"VirtualProtect", reinterpret_cast<u64>(&w_VirtualProtect)},
    {"WaitForSingleObject", reinterpret_cast<u64>(&w_WaitForSingleObject)},
    {"WaitForSingleObjectEx", reinterpret_cast<u64>(&w_WaitForSingleObjectEx)},
    {"WakeAllConditionVariable", reinterpret_cast<u64>(&w_WakeAllConditionVariable)},
    {"WakeConditionVariable", reinterpret_cast<u64>(&w_WakeConditionVariable)},
    {"WideCharToMultiByte", reinterpret_cast<u64>(&w_WideCharToMultiByte)},
    {"WriteConsoleA", reinterpret_cast<u64>(&w_WriteConsoleA)},
    {"WriteConsoleW", reinterpret_cast<u64>(&w_WriteConsoleW)},
    {"WriteFile", reinterpret_cast<u64>(&w_WriteFile)},
};

u64 ResolveWinImport(const std::string& dll, const std::string& name) {
    (void)dll;
    for (const ImportEntry& entry : g_import_table) {
        if (name == entry.name) {
            return entry.fn;
        }
    }
    return 0;
}

u64 ResolveOptionalImport(const char* name) {
    if (name == nullptr) {
        return 0;
    }
    if (std::strcmp(name, "FlsGetValue2") == 0) {
        return reinterpret_cast<u64>(&w_FlsGetValue);
    }
    if (std::strcmp(name, "GetSystemTimePreciseAsFileTime") == 0) {
        return reinterpret_cast<u64>(&w_GetSystemTimePreciseAsFileTime);
    }
    if (std::strcmp(name, "InitializeCriticalSectionEx") == 0) {
        return reinterpret_cast<u64>(&w_InitializeCriticalSectionEx);
    }
    return 0;
}

namespace {

constexpr u64 IMAGE_SIZE_FALLBACK = 0x388000ULL;

struct TlsTemplate {
    std::vector<u8> data;
    std::vector<u64> callbacks;
    u64 base{};
};

struct TebData {
    alignas(16) u8 teb[0x2000]{};
    alignas(16) u8 peb[0x2000]{};
    alignas(16) u8 params[0x1000]{};
    void* tls_array[64]{};
    u16 cmd_w[64]{};
    u16 image_w[1024]{};
};

std::mutex g_tls_mutex;
std::optional<TlsTemplate> g_tls_template;
std::mutex g_thread_tabs_mutex;
std::unordered_map<pthread_t, TebData*> g_thread_tabs;


u16* CopyUtf16(u16* dest, size_t capacity, const std::string& text) {
    const std::u16string wide = Utf8ToUtf16(text.c_str());
    const size_t count = std::min<size_t>(wide.size(), capacity == 0 ? 0 : capacity - 1);
    std::memcpy(dest, wide.data(), count * 2);
    dest[count] = 0;
    return dest;
}

void RunTlsCallbacks(u64 reason) {
    if (!g_tls_template || g_tls_template->base == 0) {
        return;
    }
    using Callback = void (__attribute__((ms_abi)) *)(u64, u32, u64);
    for (const u64 callback : g_tls_template->callbacks) {
        reinterpret_cast<Callback>(callback)(g_tls_template->base, static_cast<u32>(reason), 0);
    }
}

void SetupThread(bool process_attach) {
    if (t_teb != nullptr) {
        return;
    }
    auto* data = new TebData();
    u8* teb = data->teb;
    *reinterpret_cast<u64*>(teb + 0x30) = reinterpret_cast<u64>(teb);
    *reinterpret_cast<u64*>(teb + 0x40) = static_cast<u64>(getpid());
    *reinterpret_cast<u64*>(teb + 0x48) =
        static_cast<u64>(syscall(SYS_gettid)) + (process_attach ? 0x1000 : 0x2000);
    *reinterpret_cast<u64*>(teb + 0x58) = reinterpret_cast<u64>(data->tls_array);
    *reinterpret_cast<u64*>(teb + 0x60) = reinterpret_cast<u64>(data->peb);
    const u64 stack = reinterpret_cast<u64>(&data);
    *reinterpret_cast<u64*>(teb + 0x08) = (stack + 0x800000ULL) & ~u64{0xfff};
    *reinterpret_cast<u64*>(teb + 0x10) = (stack - 0x800000ULL) & ~u64{0xfff};

    u8* peb = data->peb;
    *reinterpret_cast<u64*>(peb + 0x10) = g_image.base;
    *reinterpret_cast<u64*>(peb + 0x20) = reinterpret_cast<u64>(data->params);
    *reinterpret_cast<u64*>(peb + 0x30) = reinterpret_cast<u64>(g_process_heap);
    *reinterpret_cast<u32*>(peb + 0xb8) = 8;
    *reinterpret_cast<u32*>(peb + 0x118) = 10;
    *reinterpret_cast<u32*>(peb + 0x11c) = 0;
    *reinterpret_cast<u32*>(peb + 0x120) = 19045;
    *reinterpret_cast<u32*>(peb + 0x124) = 2;

    if (g_tls_template) {
        const size_t length = std::max<size_t>(g_tls_template->data.size(), 1);
        auto* block = static_cast<u8*>(calloc(1, length + 16));
        if (!g_tls_template->data.empty()) {
            std::memcpy(block, g_tls_template->data.data(), g_tls_template->data.size());
        }
        data->tls_array[0] = block;
    }

    const std::string image_win = g_image.dll_win_path;
    CopyUtf16(data->image_w, std::size(data->image_w), image_win);
    const std::string command = "nvngx_dlssg";
    const std::u16string command_wide = Utf8ToUtf16(command.c_str());
    std::memcpy(data->cmd_w, command_wide.data(), std::min<size_t>(command_wide.size(), 63) * 2);

    u8* pp = data->params;
    *reinterpret_cast<u32*>(pp + 0x00) = 0x1000;
    *reinterpret_cast<u32*>(pp + 0x04) = 0x1000;
    *reinterpret_cast<u32*>(pp + 0x08) = 1;
    const auto set_unicode = [&](size_t offset, const u16* text, size_t length) {
        *reinterpret_cast<u16*>(pp + offset) = static_cast<u16>(length * 2);
        *reinterpret_cast<u16*>(pp + offset + 2) = static_cast<u16>((length + 1) * 2);
        *reinterpret_cast<u64*>(pp + offset + 8) = reinterpret_cast<u64>(text);
    };
    set_unicode(0x60, data->image_w, std::char_traits<u16>::length(data->image_w));
    set_unicode(0x70, data->cmd_w, std::char_traits<u16>::length(data->cmd_w));

    {
        std::scoped_lock lock{g_thread_tabs_mutex};
        g_thread_tabs[pthread_self()] = data;
    }
    t_teb = teb;
    t_win_thread_id = 0;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, teb) != 0) {
        LOG_WARNING(Render_Vulkan, "Apex NR could not set up a Windows thread block");
    }
    RunTlsCallbacks(process_attach ? 1 : 2);
}

void EnsureThread() {
    if (t_teb == nullptr) {
        SetupThread(false);
    }
}

u32 ReadU32(const u8* p) {
    u32 value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}
u16 ReadU16(const u8* p) {
    u16 value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}
u64 ReadU64(const u8* p) {
    u64 value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

std::string ReadMappedString(u64 base, u32 rva) {
    std::string result;
    const char* pointer = reinterpret_cast<const char*>(base + rva);
    while (*pointer != 0) {
        result.push_back(*pointer++);
    }
    return result;
}

void LocateDeferredCleanup() {
    constexpr std::array<u8, 8> ttl_pattern{0x01, 0xF2, 0x05, 0x2A, 0x01, 0x00, 0x00, 0x00};
    constexpr std::array<u8, 11> prologue{0x41, 0x57, 0x41, 0x56, 0x56, 0x57,
                                          0x53, 0x48, 0x83, 0xEC, 0x20};
    const u8* base = reinterpret_cast<const u8*>(g_image.base);
    const u64 size = g_image.image_size;
    for (u64 i = 0; i + ttl_pattern.size() <= size; ++i) {
        if (std::memcmp(base + i, ttl_pattern.data(), ttl_pattern.size()) != 0) {
            continue;
        }
        const u64 limit = std::min<u64>(i, 0x100);
        for (u64 back = 0; back <= limit; ++back) {
            const u64 start = i - back;
            if (start + prologue.size() <= size &&
                std::memcmp(base + start, prologue.data(), prologue.size()) == 0) {
                g_deferred_cleanup = g_image.base + start;
                return;
            }
        }
    }
}

bool LoadImage(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        LOG_WARNING(Render_Vulkan, "Apex NR: could not open {}", path.string());
        return false;
    }
    g_image_bytes.assign(std::istreambuf_iterator<char>(file), {});
    const u8* bytes = g_image_bytes.data();
    if (g_image_bytes.size() < 0x100 || ReadU16(bytes) != DOS_MAGIC) {
        LOG_WARNING(Render_Vulkan, "Apex NR: {} is not a PE image", path.string());
        return false;
    }
    const u32 pe_offset = ReadU32(bytes + 0x3c);
    if (static_cast<size_t>(pe_offset) + 0x100 > g_image_bytes.size() ||
        ReadU32(bytes + pe_offset) != PE_SIGNATURE) {
        return false;
    }
    const u16 machine = ReadU16(bytes + pe_offset + 4);
    const u16 section_count = ReadU16(bytes + pe_offset + 6);
    const u16 optional_size = ReadU16(bytes + pe_offset + 20);
    if (machine != 0x8664) {
        LOG_WARNING(Render_Vulkan, "Apex NR: unsupported PE machine {:#x}", machine);
        return false;
    }
    const u8* optional = bytes + pe_offset + 24;
    const u64 image_base = ReadU64(optional + 24);
    const u32 image_size = ReadU32(optional + 56);
    const u32 header_size = ReadU32(optional + 60);
    const u32 entry_rva = ReadU32(optional + 16);
    const u32 export_rva = ReadU32(optional + 112);
    const u32 import_rva = ReadU32(optional + 112 + 8);
    const u32 tls_rva = ReadU32(optional + 112 + 9 * 8);

    void* mapped = mmap(reinterpret_cast<void*>(image_base), image_size,
                        PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED) {
        LOG_WARNING(Render_Vulkan, "Apex NR: could not map the provider at {:#x}", image_base);
        return false;
    }
    std::memset(mapped, 0, image_size);
    std::memcpy(mapped, bytes, std::min<size_t>(header_size, g_image_bytes.size()));
    g_image.base = image_base;
    g_image.image_size = image_size;
    std::vector<Section> sections;
    const size_t section_table = pe_offset + 24 + optional_size;
    sections.reserve(section_count);
    for (u32 i = 0; i < section_count; ++i) {
        const u8* section = bytes + section_table + i * 40;
        const Section parsed{ReadU32(section + 12), ReadU32(section + 8), ReadU32(section + 20),
                             ReadU32(section + 16)};
        sections.push_back(parsed);
        if (parsed.rawsize != 0 && parsed.raw + parsed.rawsize <= g_image_bytes.size()) {
            std::memcpy(reinterpret_cast<u8*>(g_image.base) + parsed.va, bytes + parsed.raw,
                        std::min(parsed.rawsize, parsed.vsize != 0 ? parsed.vsize : parsed.rawsize));
        }
    }

    if (export_rva != 0) {
        const u8* exports = reinterpret_cast<const u8*>(g_image.base) + export_rva;
        const u32 name_count = ReadU32(exports + 24);
        const u32 functions_rva = ReadU32(exports + 28);
        const u32 names_rva = ReadU32(exports + 32);
        const u32 ordinals_rva = ReadU32(exports + 36);
        for (u32 i = 0; i < name_count; ++i) {
            const u32 name_rva = ReadU32(reinterpret_cast<const u8*>(g_image.base) + names_rva + i * 4);
            const u16 ordinal = ReadU16(reinterpret_cast<const u8*>(g_image.base) + ordinals_rva + i * 2);
            const u32 function_rva =
                ReadU32(reinterpret_cast<const u8*>(g_image.base) + functions_rva + ordinal * 4);
            const std::string name = ReadMappedString(g_image.base, name_rva);
            g_image.exports[name] = g_image.base + function_rva;
        }
    }

    if (import_rva != 0) {
        const u8* descriptor = reinterpret_cast<const u8*>(g_image.base) + import_rva;
        for (;;) {
            const u32 name_rva = ReadU32(descriptor + 12);
            const u32 first_thunk = ReadU32(descriptor + 16);
            if (name_rva == 0 && first_thunk == 0) {
                break;
            }
            std::string dll = ReadMappedString(g_image.base, name_rva);
            std::transform(dll.begin(), dll.end(), dll.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            u32 thunk_rva = first_thunk;
            for (;;) {
                const u64 thunk = ReadU64(reinterpret_cast<const u8*>(g_image.base) + thunk_rva);
                if (thunk == 0) {
                    break;
                }
                if ((thunk & (1ULL << 63)) != 0) {
                    return false;
                }
                const std::string import_name = ReadMappedString(g_image.base, static_cast<u32>(thunk & 0xffffffffU) + 2);
                const u64 function = ResolveWinImport(dll, import_name);
                if (function == 0) {
                    LOG_WARNING(Render_Vulkan, "Apex NR: unresolved import {}!{}", dll, import_name);
                    return false;
                }
                g_image.import_names[import_name] = function;
                *reinterpret_cast<u64*>(reinterpret_cast<u8*>(g_image.base) + thunk_rva) = function;
                thunk_rva += 8;
            }
            descriptor += 20;
        }
    }
    LocateDeferredCleanup();
    if (g_deferred_cleanup == 0) {
        LOG_WARNING(Render_Vulkan, "Apex NR: provider deferred cleanup function not found");
    }

    if (tls_rva != 0) {
        const u8* tls = reinterpret_cast<const u8*>(g_image.base) + tls_rva;
        const u64 start = ReadU64(tls + 0);
        const u64 end = ReadU64(tls + 8);
        const u64 index_address = ReadU64(tls + 16);
        const u64 callbacks_address = ReadU64(tls + 24);
        const u32 zero_fill = ReadU32(tls + 32);
        if (index_address != 0) {
            *reinterpret_cast<u32*>(index_address) = 0;
        }
        TlsTemplate tls_template;
        tls_template.base = g_image.base;
        if (end > start) {
            tls_template.data.resize(static_cast<size_t>(end - start) + zero_fill);
            std::memcpy(tls_template.data.data(), reinterpret_cast<const void*>(start),
                        static_cast<size_t>(end - start));
        } else if (zero_fill != 0) {
            tls_template.data.resize(zero_fill);
        }
        if (callbacks_address != 0) {
            const u64* callback = reinterpret_cast<const u64*>(callbacks_address);
            for (int i = 0; i < 64 && callback[i] != 0; ++i) {
                tls_template.callbacks.push_back(callback[i]);
            }
        }
        g_tls_template = std::move(tls_template);
    }

    SetupThread(true);
    if (entry_rva != 0) {
        using DllMainFn = u32 (__attribute__((ms_abi)) *)(u64, u32, u64);
        const auto entry = reinterpret_cast<DllMainFn>(g_image.base + entry_rva);
        if (entry(g_image.base, 1, 0) == 0) {
            LOG_WARNING(Render_Vulkan, "Apex NR: provider DllMain failed");
            return false;
        }
    }
    return true;
}

bool IsProviderValid(const std::filesystem::path& directory) {
    std::error_code ec;
    return std::filesystem::is_regular_file(directory / "nvngx_dlssg.dll", ec) &&
           std::filesystem::is_directory(directory / "programs", ec);
}

std::filesystem::path SearchProvider(const std::filesystem::path& root) {
    if (root.empty()) {
        return {};
    }
    const std::vector<std::filesystem::path> candidates{
        root,
        root / "dlssg",
        root / "Apex Neural Rendering FG" / "dlssg",
        root / "V.B20" / "Apex Neural Rendering FG" / "dlssg",
    };
    for (const auto& candidate : candidates) {
        if (IsProviderValid(candidate)) {
            return candidate;
        }
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (entry.is_directory(ec) && IsProviderValid(entry.path())) {
            return entry.path();
        }
    }
    return {};
}

struct NgxResource {
    struct ImageViewInfo {
        VkImageView view;
        VkImage image;
        VkImageSubresourceRange range;
        VkFormat format;
        u32 width;
        u32 height;
    } view;
    u32 kind;
    u8 read_write;
};
static_assert(sizeof(NgxResource::ImageViewInfo) == 48);
static_assert(sizeof(NgxResource) == 56);

NgxResource MakeResource(const ApexNr::ImageResource& image, bool read_write) {
    NgxResource resource{};
    resource.view.view = image.view;
    resource.view.image = image.image;
    resource.view.range = {image.aspect, 0, 1, 0, 1};
    resource.view.format = image.format;
    resource.view.width = image.extent.width;
    resource.view.height = image.extent.height;
    resource.kind = 0;
    resource.read_write = read_write ? 1 : 0;
    return resource;
}

u64 ExportAddress(const char* name) {
    const auto it = g_image.exports.find(name);
    return it == g_image.exports.end() ? 0 : it->second;
}

struct ProviderState {
    VkDevice device{};
    VkInitFn init{};
    VkPopulateFn populate{};
    VkCreateFeatureFn create{};
    VkEvaluateFeatureFn evaluate{};
    VkReleaseFeatureFn release{};
    VkShutdownFn shutdown{};
    u32 max_generated{5};
    bool initialized{};
    bool image_loaded{};
};

ProviderState g_provider;
std::mutex g_provider_mutex;

}

struct Feature {
    void* handle{};
    Params* params{};
    VkExtent2D extent{};
    VkFormat format{VK_FORMAT_UNDEFINED};
};

namespace {

void SetCreationParams(Params* params, VkExtent2D extent, VkFormat format, VkExtent2D render,
                       bool hdr) {
    SetU32(params, "CreationNodeMask", 1);
    SetU32(params, "VisibilityNodeMask", 1);
    SetU32(params, "DLSSG.Width", extent.width);
    SetU32(params, "DLSSG.Height", extent.height);
    SetU32(params, "DLSSG.BackbufferFormat", static_cast<u32>(format));
    SetU32(params, "DLSSG.RenderWidth", render.width);
    SetU32(params, "DLSSG.RenderHeight", render.height);
    SetU32(params, "Width", extent.width);
    SetU32(params, "Height", extent.height);
    SetU32(params, "DLSSG.InternalWidth", render.width);
    SetU32(params, "DLSSG.InternalHeight", render.height);
    SetU32(params, "DLSSG.DynamicResolution", 0);
    SetU32(params, "DLSSG.BackbufferSubrectWidth", extent.width);
    SetU32(params, "DLSSG.BackbufferSubrectHeight", extent.height);
    SetU32(params, "DLSSG.ColorBuffersHDR", hdr ? 1 : 0);
}

void SetEvaluateParams(Params* params, const Feature& feature, const ApexNr::ImageResource& back,
                       NgxResource& back_resource, const ApexNr::ImageResource& depth,
                       NgxResource& depth_resource, const ApexNr::ImageResource& motion,
                       NgxResource& motion_resource, const ApexNr::ImageResource& output,
                       NgxResource& output_resource, VkExtent2D render, u32 count, u32 index,
                       bool reset, bool hdr) {
    back_resource = MakeResource(back, false);
    depth_resource = MakeResource(depth, false);
    motion_resource = MakeResource(motion, false);
    output_resource = MakeResource(output, true);
    static f32 identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
    };
    SetPtr(params, "DLSSG.Backbuffer", &back_resource);
    SetPtr(params, "DLSSG.HUDLess", &back_resource);
    SetPtr(params, "DLSSG.Depth", &depth_resource);
    SetPtr(params, "DLSSG.MVecs", &motion_resource);
    SetPtr(params, "DLSSG.OutputInterpolated", &output_resource);
    SetU32(params, "DLSSG.MultiFrameCount", count);
    SetU32(params, "DLSSG.MultiFrameIndex", index);
    SetU32(params, "DLSSG.Reset", reset ? 1 : 0);
    SetPtr(params, "DLSSG.CameraViewToClip", identity);
    SetPtr(params, "DLSSG.ClipToCameraView", identity);
    SetPtr(params, "DLSSG.ClipToLensClip", identity);
    SetPtr(params, "DLSSG.ClipToPrevClip", identity);
    SetPtr(params, "DLSSG.PrevClipToClip", identity);
    SetF32(params, "DLSSG.CameraPosX", 0.0f);
    SetF32(params, "DLSSG.CameraPosY", 0.0f);
    SetF32(params, "DLSSG.CameraPosZ", 0.0f);
    SetF32(params, "DLSSG.CameraRightX", 1.0f);
    SetF32(params, "DLSSG.CameraRightY", 0.0f);
    SetF32(params, "DLSSG.CameraRightZ", 0.0f);
    SetF32(params, "DLSSG.CameraUpX", 0.0f);
    SetF32(params, "DLSSG.CameraUpY", 1.0f);
    SetF32(params, "DLSSG.CameraUpZ", 0.0f);
    SetF32(params, "DLSSG.CameraFwdX", 0.0f);
    SetF32(params, "DLSSG.CameraFwdY", 0.0f);
    SetF32(params, "DLSSG.CameraFwdZ", 1.0f);
    SetF32(params, "DLSSG.MvecScaleX", 1.0f);
    SetF32(params, "DLSSG.MvecScaleY", 1.0f);
    SetF32(params, "DLSSG.JitterOffsetX", 0.0f);
    SetF32(params, "DLSSG.JitterOffsetY", 0.0f);
    SetU32(params, "DLSSG.MvecJittered", 0);
    SetF32(params, "DLSSG.CameraNear", 0.1f);
    SetF32(params, "DLSSG.CameraFar", 1000.0f);
    SetF32(params, "DLSSG.CameraFOV", 1.0f);
    SetF32(params, "DLSSG.CameraAspectRatio",
           static_cast<f32>(feature.extent.width) / static_cast<f32>(feature.extent.height));
    SetU32(params, "DLSSG.ColorBuffersHDR", hdr ? 1 : 0);
    SetU32(params, "DLSSG.DepthInverted", 0);
    SetU32(params, "DLSSG.CameraMotionIncluded", 1);
    SetU32(params, "DLSSG.NotRenderingGameFrames", 0);
    SetU32(params, "DLSSG.OrthoProjection", 0);
    SetU32(params, "DLSSG.MvecDilated", 0);
    SetU32(params, "DLSSG.MenuDetectionEnabled", 0);
    SetU32(params, "DLSSG.MVecsSubrectWidth", render.width);
    SetU32(params, "DLSSG.MVecsSubrectHeight", render.height);
    SetU32(params, "DLSSG.DepthSubrectWidth", render.width);
    SetU32(params, "DLSSG.DepthSubrectHeight", render.height);
    SetU32(params, "DLSSG.HUDLessSubrectWidth", feature.extent.width);
    SetU32(params, "DLSSG.HUDLessSubrectHeight", feature.extent.height);
    SetU32(params, "DLSSG.InputBackbufferSubrectWidth", feature.extent.width);
    SetU32(params, "DLSSG.InputBackbufferSubrectHeight", feature.extent.height);
    SetU32(params, "DLSSG.OutputInterpolatedSubrectWidth", feature.extent.width);
    SetU32(params, "DLSSG.OutputInterpolatedSubrectHeight", feature.extent.height);
}

}

std::filesystem::path FindProviderDirectory() {
    if (const char* override_dir = std::getenv("EDEN_APEX_NR_DIR");
        override_dir != nullptr && override_dir[0] != 0) {
        if (const auto found = SearchProvider(override_dir); !found.empty()) {
            return found;
        }
    }
    return SearchProvider(Common::FS::GetEdenPath(Common::FS::EdenPath::ApexNrDir));
}

Provider& Provider::Instance() {
    static Provider provider;
    return provider;
}

Provider::~Provider() = default;

bool Provider::Initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice vk_device,
                          PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                          PFN_vkGetDeviceProcAddr get_device_proc_addr,
                          const std::filesystem::path& provider_directory,
                          const std::filesystem::path& cache_directory) {
    std::scoped_lock lock{g_provider_mutex};
    if (g_provider.initialized && g_provider.device == vk_device) {
        return true;
    }
    if (g_provider.initialized) {
        if (g_provider.shutdown != nullptr) {
            EnsureThread();
            g_provider.shutdown(g_provider.device);
        }
        g_provider.initialized = false;
    }
    const std::filesystem::path directory =
        provider_directory.empty() ? FindProviderDirectory() : provider_directory;
    if (directory.empty()) {
        LOG_WARNING(Render_Vulkan,
                    "Apex NR is selected but not installed; extract the Apex NR addon into {}",
                    Common::FS::GetEdenPath(Common::FS::EdenPath::ApexNrDir).string());
        return false;
    }
    g_image.dll_path = (directory / "nvngx_dlssg.dll").string();
    g_image.dll_win_path = WinPathFromHost(directory / "nvngx_dlssg.dll");
    if (!g_provider.image_loaded) {
        if (!LoadImage(directory / "nvngx_dlssg.dll")) {
            return false;
        }
        g_provider.image_loaded = true;
    }
    std::error_code ec;
    std::filesystem::create_directories(cache_directory, ec);
    const std::string cache_win = WinPathFromHost(cache_directory);
    const std::u16string cache_wide = Utf8ToUtf16(cache_win.c_str());

    VulkanBridge& bridge = VkBridge();
    {
        std::scoped_lock bridge_lock{bridge.mutex};
        bridge.gipa = reinterpret_cast<PfnNativeGipa>(get_instance_proc_addr);
        bridge.gdpa = reinterpret_cast<PfnNativeGdpa>(get_device_proc_addr);
        bridge.instance = instance;
        bridge.thunks.clear();
        bridge.page = nullptr;
        bridge.used = 0;
    }

    const u64 init_addr = ExportAddress("NVSDK_NGX_VULKAN_Init_Ext2");
    const u64 populate_addr = ExportAddress("NVSDK_NGX_VULKAN_PopulateParameters_Impl");
    const u64 create_addr = ExportAddress("NVSDK_NGX_VULKAN_CreateFeature1");
    const u64 evaluate_addr = ExportAddress("NVSDK_NGX_VULKAN_EvaluateFeature");
    const u64 release_addr = ExportAddress("NVSDK_NGX_VULKAN_ReleaseFeature");
    if (init_addr == 0 || populate_addr == 0 || create_addr == 0 || evaluate_addr == 0 ||
        release_addr == 0) {
        LOG_WARNING(Render_Vulkan, "Apex NR provider is missing its NGX exports");
        return false;
    }
    g_provider.device = vk_device;
    g_provider.init = reinterpret_cast<VkInitFn>(init_addr);
    g_provider.populate = reinterpret_cast<VkPopulateFn>(populate_addr);
    g_provider.create = reinterpret_cast<VkCreateFeatureFn>(create_addr);
    g_provider.evaluate = reinterpret_cast<VkEvaluateFeatureFn>(evaluate_addr);
    g_provider.release = reinterpret_cast<VkReleaseFeatureFn>(release_addr);
    g_provider.shutdown = reinterpret_cast<VkShutdownFn>(ExportAddress("NVSDK_NGX_VULKAN_Shutdown1"));

    EnsureThread();
    Params* init_params = NewParams();
    const u32 code = g_provider.init(
        0x50454e47ULL, reinterpret_cast<const u16*>(cache_wide.c_str()), instance, physical,
        vk_device, reinterpret_cast<void*>(&apex_nr_vk_get_instance_proc_addr),
        reinterpret_cast<void*>(&apex_nr_vk_get_device_proc_addr), NGX_VERSION_API, init_params);
    DeleteParams(init_params);
    if (!NgxOk(code)) {
        LOG_WARNING(Render_Vulkan, "Apex NR failed to initialize Vulkan ({:#x})", code);
        g_provider.device = nullptr;
        return false;
    }
    Params* caps = NewParams();
    const u32 populated = g_provider.populate(caps);
    u64 max_frames = 1;
    if (NgxOk(populated)) {
        GiveU64(caps, "DLSSG.MultiFrameCountMax", &max_frames);
    }
    DeleteParams(caps);
    g_provider.max_generated = static_cast<u32>(std::clamp<u64>(max_frames, 1, 5));
    g_provider.initialized = true;
    available = true;
    this->device = static_cast<void*>(g_provider.device);
    max_generated = g_provider.max_generated;
    LOG_INFO(Render_Vulkan, "Apex NR frame generation ready ({}x max)", max_generated);
    return true;
}

void Provider::Shutdown() {
    std::scoped_lock lock{g_provider_mutex};
    available = false;
    if (!g_provider.initialized) {
        return;
    }
    EnsureThread();
    if (g_deferred_cleanup != 0) {
        using CleanupFn = void (__attribute__((ms_abi)) *)();
        g_qpc_bias_us.store(6000000);
        reinterpret_cast<CleanupFn>(g_deferred_cleanup)();
        g_qpc_bias_us.store(0);
    }
    if (g_provider.shutdown != nullptr) {
        g_provider.shutdown(g_provider.device);
    }
    g_provider.initialized = false;
    g_provider.device = nullptr;
    device = nullptr;
    max_generated = 0;
}

bool Provider::IsAvailable() const {
    return available;
}

u32 Provider::MaxGeneratedFrames() const {
    return max_generated == 0 ? 1 : max_generated;
}

Feature* Provider::CreateFeature(VkCommandBuffer cmdbuf, VkExtent2D extent, VkFormat format,
                                 VkExtent2D render_extent, bool hdr) {
    std::scoped_lock lock{g_provider_mutex};
    if (!available || !g_provider.initialized) {
        return nullptr;
    }
    EnsureThread();
    auto* feature = new Feature();
    feature->params = NewParams();
    feature->extent = extent;
    feature->format = format;
    SetCreationParams(feature->params, extent, format, render_extent, hdr);
    void* handle = nullptr;
    const u32 code = g_provider.create(g_provider.device, cmdbuf, NGX_FEATURE_FRAME_GENERATION,
                                       feature->params, &handle);
    if (!NgxOk(code) || handle == nullptr) {
        LOG_WARNING(Render_Vulkan, "Apex NR could not create its feature ({:#x})", code);
        DeleteParams(feature->params);
        delete feature;
        return nullptr;
    }
    feature->handle = handle;
    return feature;
}

bool Provider::Evaluate(VkCommandBuffer cmdbuf, Feature& feature, const ImageResource& backbuffer,
                        const ImageResource& depth, const ImageResource& motion,
                        const ImageResource& output, VkExtent2D render_extent, u32 multi_frame_count,
                        u32 multi_frame_index, bool reset, bool hdr) {
    std::scoped_lock lock{g_provider_mutex};
    if (!available || !g_provider.initialized || feature.handle == nullptr) {
        return false;
    }
    EnsureThread();
    NgxResource back_resource{};
    NgxResource depth_resource{};
    NgxResource motion_resource{};
    NgxResource output_resource{};
    SetEvaluateParams(feature.params, feature, backbuffer, back_resource, depth, depth_resource,
                      motion, motion_resource, output, output_resource, render_extent,
                      multi_frame_count, multi_frame_index, reset, hdr);
    const u32 code = g_provider.evaluate(cmdbuf, feature.handle, feature.params, nullptr);
    return NgxOk(code);
}

void Provider::DestroyFeature(Feature* feature) {
    if (feature == nullptr) {
        return;
    }
    std::scoped_lock lock{g_provider_mutex};
    EnsureThread();
    if (feature->handle != nullptr && g_provider.release != nullptr) {
        g_provider.release(feature->handle);
    }
    DeleteParams(feature->params);
    delete feature;
}

#else

std::filesystem::path FindProviderDirectory() {
    return {};
}

Provider& Provider::Instance() {
    static Provider provider;
    return provider;
}

Provider::~Provider() = default;

bool Provider::Initialize(VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                          PFN_vkGetDeviceProcAddr, const std::filesystem::path&,
                          const std::filesystem::path&) {
    return false;
}

void Provider::Shutdown() {
    available = false;
}

bool Provider::IsAvailable() const {
    return false;
}

u32 Provider::MaxGeneratedFrames() const {
    return 1;
}

Feature* Provider::CreateFeature(VkCommandBuffer, VkExtent2D, VkFormat, VkExtent2D, bool) {
    return nullptr;
}

bool Provider::Evaluate(VkCommandBuffer, Feature&, const ImageResource&, const ImageResource&,
                        const ImageResource&, const ImageResource&, VkExtent2D, u32, u32, bool,
                        bool) {
    return false;
}

void Provider::DestroyFeature(Feature*) {
}

#endif
}
