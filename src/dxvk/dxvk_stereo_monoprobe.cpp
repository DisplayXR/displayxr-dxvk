#include "dxvk_stereo_monoprobe.h"

#include "dxvk_format.h"
#include "dxvk_stereo_autoconv.h"

#include "../util/log/log.h"

#include <dxvk_stereo_mono_reduce.h>

namespace dxvk {

  DxvkStereoMonoProbe::DxvkStereoMonoProbe(const Rc<DxvkDevice>& device)
  : m_device(device) {
    createPipeline();
    createBuffers();
  }


  DxvkStereoMonoProbe::~DxvkStereoMonoProbe() {
    auto vk = m_device->vkd();

    if (m_pipeline)
      vk->vkDestroyPipeline(vk->device(), m_pipeline, nullptr);
  }


  void DxvkStereoMonoProbe::createPipeline() {
    // 0 = back buffer (sampled, both layers), 1 = luma buffer (storage).
    static const std::array<DxvkDescriptorSetLayoutBinding, 2> bindings = {{
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  1u, VK_SHADER_STAGE_COMPUTE_BIT },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT },
    }};

    m_layout = m_device->createBuiltInPipelineLayout(0u,
      VK_SHADER_STAGE_COMPUTE_BIT, sizeof(PushConstants),
      bindings.size(), bindings.data());

    m_pipeline = m_device->createBuiltInComputePipeline(m_layout,
      util::DxvkBuiltInShaderStage(dxvk_stereo_mono_reduce, nullptr));
  }


  void DxvkStereoMonoProbe::createBuffers() {
    DxvkBufferCreateInfo gpuInfo = { };
    gpuInfo.size   = BufferSize;
    gpuInfo.usage  = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                   | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    gpuInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                   | VK_PIPELINE_STAGE_TRANSFER_BIT;
    gpuInfo.access = VK_ACCESS_SHADER_WRITE_BIT
                   | VK_ACCESS_SHADER_READ_BIT
                   | VK_ACCESS_TRANSFER_READ_BIT;
    gpuInfo.debugName = "Stereo mono probe grid";

    m_gpuBuffer = m_device->createBuffer(gpuInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    DxvkBufferCreateInfo stagingInfo = { };
    stagingInfo.size   = BufferSize;
    stagingInfo.usage  = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    stagingInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT
                       | VK_PIPELINE_STAGE_HOST_BIT;
    stagingInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT
                       | VK_ACCESS_HOST_READ_BIT;
    stagingInfo.debugName = "Stereo mono probe readback";

    for (auto& slot : m_slots) {
      slot.buffer = m_device->createBuffer(stagingInfo,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
      | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
  }


  bool DxvkStereoMonoProbe::encodesOnRead(VkFormat format) {
    // The detector works on display-encoded values. An sRGB view decodes
    // on read and a float back buffer holds linear light: both are
    // re-encoded in the shader.
    const DxvkFormatInfo* info = lookupFormatInfo(format);

    if (!info)
      return false;

    if (info->flags.test(DxvkFormatFlag::ColorSpaceSrgb))
      return true;

    switch (format) {
      case VK_FORMAT_R16G16B16A16_SFLOAT:
      case VK_FORMAT_R32G32B32A32_SFLOAT:
      case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return true;
      default:
        return false;
    }
  }


  void DxvkStereoMonoProbe::sample(
          DxvkContext*          ctx,
    const Rc<DxvkImage>&        image) {
    if (!ctx || image == nullptr || !m_pipeline)
      return;

    uint64_t now = DxvkStereoAutoConv::nowNs();
    uint64_t last = m_lastSampleNs.load(std::memory_order_relaxed);

    if (last && now - last < m_periodNs.load(std::memory_order_relaxed))
      return;

    // Never stall: if the GPU has not retired the oldest slot yet, skip.
    Slot& slot = m_slots[m_writeIndex];

    if (slot.pending.load(std::memory_order_acquire))
      return;

    const DxvkImageCreateInfo& info = image->info();
    const DxvkFormatInfo* formatInfo = lookupFormatInfo(info.format);

    if (!info.extent.width || !info.extent.height)
      return;

    if (!(info.usage & VK_IMAGE_USAGE_SAMPLED_BIT)
     || info.sampleCount != VK_SAMPLE_COUNT_1_BIT
     || !formatInfo || formatInfo->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT
     || formatInfo->flags.any(DxvkFormatFlag::SampledUInt, DxvkFormatFlag::SampledSInt)) {
      if (!m_warnedUnsampleable) {
        m_warnedUnsampleable = true;
        Logger::warn(str::format("stereo auto 2D: back buffer not sampleable (format ",
          info.format, ", usage ", info.usage, ", samples ", info.sampleCount, "), automatic 2D is off"));
      }
      return;
    }

    uint32_t layers = std::min(2u, info.numLayers);

    DxvkImageViewKey viewKey = { };
    viewKey.viewType   = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewKey.usage      = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewKey.format     = info.format;
    viewKey.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
    viewKey.mipIndex   = 0u;
    viewKey.mipCount   = 1u;
    viewKey.layerIndex = 0u;
    viewKey.layerCount = layers;

    Rc<DxvkImageView> view = image->createView(viewKey);

    VkImageSubresourceRange range = image->getAvailableSubresources();
    range.baseMipLevel   = 0u;
    range.levelCount     = 1u;
    range.baseArrayLayer = 0u;
    range.layerCount     = layers;

    VkImageLayout oldLayout = image->queryLayout(range);

    // Nothing was ever rendered into it (or the layers disagree): skip.
    if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
     || oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED
     || oldLayout == VK_IMAGE_LAYOUT_MAX_ENUM)
      return;

    // Hand the command list over as DxvkStereoAutoConv::sample does: the
    // context ends its pass and barrier tracking, we record our own
    // barriers, and whatever the game records next re-binds its state.
    Rc<DxvkCommandList> cmd = ctx->beginExternalRendering();

    VkImageLayout readLayout = view->getLayout();

    DxvkResourceBufferInfo gpuSlice = m_gpuBuffer->getSliceInfo();
    DxvkResourceBufferInfo stagingSlice = slot.buffer->getSliceInfo();

    // --- Before the dispatch: image -> shader read, grid buffer WAR
    {
      VkImageMemoryBarrier2 imageBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
      imageBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
      imageBarrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
      imageBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      imageBarrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      imageBarrier.oldLayout     = oldLayout;
      imageBarrier.newLayout     = readLayout;
      imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.image         = image->handle();
      imageBarrier.subresourceRange = range;

      VkBufferMemoryBarrier2 bufferBarrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2 };
      bufferBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
      bufferBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
      bufferBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      bufferBarrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
      bufferBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bufferBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bufferBarrier.buffer        = gpuSlice.buffer;
      bufferBarrier.offset        = gpuSlice.offset;
      bufferBarrier.size          = gpuSlice.size;

      VkDependencyInfo depInfo = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
      depInfo.bufferMemoryBarrierCount = 1u;
      depInfo.pBufferMemoryBarriers = &bufferBarrier;
      depInfo.imageMemoryBarrierCount = 1u;
      depInfo.pImageMemoryBarriers = &imageBarrier;

      cmd->cmdPipelineBarrier(DxvkCmdBuffer::ExecBuffer, &depInfo);
    }

    // --- Dispatch: one workgroup per cell and eye
    {
      std::array<DxvkDescriptorWrite, 2> descriptors = { };

      auto& imageDescriptor = descriptors[0];
      imageDescriptor.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      imageDescriptor.descriptor = view->getDescriptor();

      auto& lumaDescriptor = descriptors[1];
      lumaDescriptor.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      lumaDescriptor.buffer = gpuSlice;

      PushConstants push = { };
      push.width  = info.extent.width;
      push.height = info.extent.height;
      push.layers = layers;
      push.encode = encodesOnRead(info.format) ? 1u : 0u;

      cmd->cmdBindPipeline(DxvkCmdBuffer::ExecBuffer,
        VK_PIPELINE_BIND_POINT_COMPUTE, m_pipeline);

      cmd->bindResources(DxvkCmdBuffer::ExecBuffer,
        m_layout, descriptors.size(), descriptors.data(),
        sizeof(push), &push);

      cmd->cmdDispatch(DxvkCmdBuffer::ExecBuffer, DXR_FLAT_GRID_X, DXR_FLAT_GRID_Y, 2u);
    }

    // --- After the dispatch: image back to where the context left it,
    //     grid buffer -> transfer read
    {
      VkImageMemoryBarrier2 imageBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
      imageBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      imageBarrier.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      imageBarrier.dstStageMask  = info.stages;
      imageBarrier.dstAccessMask = info.access;
      imageBarrier.oldLayout     = readLayout;
      imageBarrier.newLayout     = oldLayout;
      imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.image         = image->handle();
      imageBarrier.subresourceRange = range;

      VkBufferMemoryBarrier2 bufferBarrier = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2 };
      bufferBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      bufferBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
      bufferBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
      bufferBarrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
      bufferBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bufferBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bufferBarrier.buffer        = gpuSlice.buffer;
      bufferBarrier.offset        = gpuSlice.offset;
      bufferBarrier.size          = gpuSlice.size;

      VkDependencyInfo depInfo = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
      depInfo.bufferMemoryBarrierCount = 1u;
      depInfo.pBufferMemoryBarriers = &bufferBarrier;
      depInfo.imageMemoryBarrierCount = 1u;
      depInfo.pImageMemoryBarriers = &imageBarrier;

      cmd->cmdPipelineBarrier(DxvkCmdBuffer::ExecBuffer, &depInfo);
    }

    // --- Copy into the ring slot, then make it visible to the host
    {
      VkBufferCopy2 region = { VK_STRUCTURE_TYPE_BUFFER_COPY_2 };
      region.srcOffset = gpuSlice.offset;
      region.dstOffset = stagingSlice.offset;
      region.size      = BufferSize;

      VkCopyBufferInfo2 copyInfo = { VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2 };
      copyInfo.srcBuffer   = gpuSlice.buffer;
      copyInfo.dstBuffer   = stagingSlice.buffer;
      copyInfo.regionCount = 1u;
      copyInfo.pRegions    = &region;

      cmd->cmdCopyBuffer(DxvkCmdBuffer::ExecBuffer, &copyInfo);

      VkMemoryBarrier2 hostBarrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
      hostBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
      hostBarrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
      hostBarrier.dstStageMask  = VK_PIPELINE_STAGE_2_HOST_BIT;
      hostBarrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;

      VkDependencyInfo depInfo = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
      depInfo.memoryBarrierCount = 1u;
      depInfo.pMemoryBarriers = &hostBarrier;

      cmd->cmdPipelineBarrier(DxvkCmdBuffer::ExecBuffer, &depInfo);
    }

    // Keep everything alive until the GPU is done; the Write tracking on
    // the slot's buffer is what poll() tests to know the data has landed.
    cmd->track(image, DxvkAccess::Read);
    cmd->track(m_gpuBuffer, DxvkAccess::Write);
    cmd->track(slot.buffer, DxvkAccess::Write);

    slot.pending.store(true, std::memory_order_release);

    m_writeIndex = (m_writeIndex + 1u) % RingSize;
    m_lastSampleNs.store(now, std::memory_order_relaxed);
  }


  bool DxvkStereoMonoProbe::poll(dxr_flat_measurement& result) {
    Slot& slot = m_slots[m_readIndex];

    if (!slot.pending.load(std::memory_order_acquire))
      return false;

    // Still being written by the GPU (or not yet submitted): come back later.
    if (slot.buffer->isInUse(DxvkAccess::Write))
      return false;

    const float* luma = reinterpret_cast<const float*>(slot.buffer->mapPtr(0));
    bool ok = luma != nullptr;

    if (ok) {
      result = dxr_flat_measure(luma, luma + DXR_FLAT_CELLS, &m_params);

      // Both eyes black (no cell above DarkCellMax): no verdict, whatever
      // faint detail the grid still holds.
      float brightest = 0.0f;

      for (uint32_t i = 0; i < LumaCount; i++)
        brightest = std::max(brightest, luma[i]);

      if (brightest <= DarkCellMax) {
        result.verdict = DXR_FLAT_VERDICT_NONE;
        result.flat = 0;
      }
    }

    slot.pending.store(false, std::memory_order_release);
    m_readIndex = (m_readIndex + 1u) % RingSize;
    return ok;
  }

}
