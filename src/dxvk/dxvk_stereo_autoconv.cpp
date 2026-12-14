#include "dxvk_stereo_autoconv.h"

#include "dxvk_format.h"

#include "../util/util_time.h"
#include "../util/log/log.h"

#include <dxvk_stereo_depth_reduce.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace dxvk {

  DxvkStereoAutoConv::DxvkStereoAutoConv(const Rc<DxvkDevice>& device)
  : m_device(device) {
    u_lift_autoconv_params_default(&m_params);
    u_lift_autoconv_filter_params_default(&m_filterParams);
    u_lift_autoconv_filter_reset(&m_filter);

    m_lastEstimate.peak_h = -1.0f;
    m_sortScratch.reserve(BlockCount);

    createPipeline();
    createBuffers();
  }


  DxvkStereoAutoConv::~DxvkStereoAutoConv() {
    auto vk = m_device->vkd();

    if (m_pipeline)
      vk->vkDestroyPipeline(vk->device(), m_pipeline, nullptr);
  }


  uint64_t DxvkStereoAutoConv::nowNs() {
    auto now = dxvk::high_resolution_clock::now().time_since_epoch();
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
  }


  void DxvkStereoAutoConv::setRateHz(float hz) {
    if (!(hz > 0.0f))
      hz = 8.0f;

    hz = std::min(hz, 60.0f);
    m_periodNs.store(uint64_t(1.0e9 / double(hz)), std::memory_order_relaxed);
  }


  void DxvkStereoAutoConv::setStaleTimeoutSeconds(float seconds) {
    if (!(seconds > 0.0f))
      seconds = 2.0f;

    m_staleNs.store(uint64_t(double(seconds) * 1.0e9), std::memory_order_relaxed);
  }


  void DxvkStereoAutoConv::reset() {
    u_lift_autoconv_filter_reset(&m_filter);
    m_lastEstimate = { };
    m_lastEstimate.peak_h = -1.0f;
    m_rangeMin = 0.0f;
    m_rangeMax = 0.0f;
    m_nearH = 0.0f;
    m_farH = 0.0f;
    m_lastMeasureNs = 0u;
  }


  void DxvkStereoAutoConv::createPipeline() {
    // Binding order is the descriptor order handed to bindResources:
    // 0 = depth (sampled, layer 0), 1 = block buffer (storage). No sampler
    // heap: the shader uses texelFetch only.
    static const std::array<DxvkDescriptorSetLayoutBinding, 2> bindings = {{
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  1u, VK_SHADER_STAGE_COMPUTE_BIT },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT },
    }};

    m_layout = m_device->createBuiltInPipelineLayout(0u,
      VK_SHADER_STAGE_COMPUTE_BIT, sizeof(PushConstants),
      bindings.size(), bindings.data());

    m_pipeline = m_device->createBuiltInComputePipeline(m_layout,
      util::DxvkBuiltInShaderStage(dxvk_stereo_depth_reduce, nullptr));
  }


  void DxvkStereoAutoConv::createBuffers() {
    DxvkBufferCreateInfo gpuInfo = { };
    gpuInfo.size   = BufferSize;
    gpuInfo.usage  = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                   | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    gpuInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                   | VK_PIPELINE_STAGE_TRANSFER_BIT;
    gpuInfo.access = VK_ACCESS_SHADER_WRITE_BIT
                   | VK_ACCESS_SHADER_READ_BIT
                   | VK_ACCESS_TRANSFER_READ_BIT;
    gpuInfo.debugName = "Stereo autoconv blocks";

    m_gpuBuffer = m_device->createBuffer(gpuInfo,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    // Readback ring: the same memory class as a D3D11 staging buffer that
    // is mapped for reading (d3d11_buffer.cpp GetMemoryFlags).
    DxvkBufferCreateInfo stagingInfo = { };
    stagingInfo.size   = BufferSize;
    stagingInfo.usage  = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    stagingInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT
                       | VK_PIPELINE_STAGE_HOST_BIT;
    stagingInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT
                       | VK_ACCESS_HOST_READ_BIT;
    stagingInfo.debugName = "Stereo autoconv readback";

    for (auto& slot : m_slots) {
      slot.buffer = m_device->createBuffer(stagingInfo,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
      | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
  }


  bool DxvkStereoAutoConv::prepareImage(
          DxvkContext*          ctx,
    const Rc<DxvkImage>&        depth) {
    const DxvkFormatInfo* formatInfo = lookupFormatInfo(depth->info().format);

    if (!formatInfo || !(formatInfo->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT))
      return false;

    if (depth->info().sampleCount != VK_SAMPLE_COUNT_1_BIT)
      return false;

    // A DSV-only texture (no D3D11_BIND_SHADER_RESOURCE) was created
    // without SAMPLED usage. The same path mip generation takes: let the
    // context re-create the backing storage with the usage added. This is
    // a one-off per image; a shared or imported image refuses and we skip.
    DxvkImageUsageInfo usageInfo = { };
    usageInfo.usage  = VK_IMAGE_USAGE_SAMPLED_BIT;
    usageInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    usageInfo.access = VK_ACCESS_SHADER_READ_BIT;

    return ctx->ensureImageCompatibility(depth, usageInfo);
  }


  void DxvkStereoAutoConv::sample(
          DxvkContext*          ctx,
    const Rc<DxvkImage>&        depth,
          uint32_t              mode) {
    if (!ctx || depth == nullptr || mode == ModeUndetected || !m_pipeline)
      return;

    uint64_t now = nowNs();
    uint64_t last = m_lastSampleNs.load(std::memory_order_relaxed);

    if (last && now - last < m_periodNs.load(std::memory_order_relaxed))
      return;

    // Never stall: if the GPU has not retired the oldest slot yet, skip.
    Slot& slot = m_slots[m_writeIndex];

    if (slot.pending.load(std::memory_order_acquire))
      return;

    VkExtent3D extent = depth->info().extent;

    if (!extent.width || !extent.height)
      return;

    if (!prepareImage(ctx, depth)) {
      if (!m_warnedUnsampleable) {
        m_warnedUnsampleable = true;
        Logger::warn(str::format("stereo autoconv: depth image not sampleable (format ",
          depth->info().format, "), auto-convergence falls back"));
      }
      return;
    }

    // Layer 0 of the depth image, depth aspect, as the DSV's L view
    // derives it. Layout: the read-only depth layout, or whatever the
    // image can offer (GENERAL under unified layouts).
    DxvkImageViewKey viewKey = { };
    viewKey.viewType   = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewKey.usage      = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewKey.format     = depth->info().format;
    viewKey.layout     = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    viewKey.aspects    = VK_IMAGE_ASPECT_DEPTH_BIT;
    viewKey.mipIndex   = 0u;
    viewKey.mipCount   = 1u;
    viewKey.layerIndex = 0u;
    viewKey.layerCount = 1u;

    Rc<DxvkImageView> view = depth->createView(viewKey);

    // Hand the command list over, exactly as the swap chain blitter does:
    // the context ends its pass and barrier tracking, we record our own
    // barriers, and whatever the game records next re-binds its state.
    Rc<DxvkCommandList> cmd = ctx->beginExternalRendering();

    // Barriers and layout transitions cover every aspect of the subresource
    // (a combined depth/stencil image transitions as one).
    VkImageSubresourceRange range = depth->getAvailableSubresources();
    range.baseMipLevel   = 0u;
    range.levelCount     = 1u;
    range.baseArrayLayer = 0u;
    range.layerCount     = 1u;

    VkImageLayout oldLayout = depth->queryLayout(range);

    // Nothing was ever rendered into it (or the layers disagree): skip.
    if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
     || oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED
     || oldLayout == VK_IMAGE_LAYOUT_MAX_ENUM)
      return;

    VkImageLayout readLayout = view->getLayout();

    DxvkResourceBufferInfo gpuSlice = m_gpuBuffer->getSliceInfo();
    DxvkResourceBufferInfo stagingSlice = slot.buffer->getSliceInfo();

    // --- Before the dispatch: depth → shader read, block buffer WAR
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
      imageBarrier.image         = depth->handle();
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

    // --- Dispatch: one workgroup per grid block
    {
      std::array<DxvkDescriptorWrite, 2> descriptors = { };

      auto& depthDescriptor = descriptors[0];
      depthDescriptor.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      depthDescriptor.descriptor = view->getDescriptor();

      auto& blockDescriptor = descriptors[1];
      blockDescriptor.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      blockDescriptor.buffer = gpuSlice;

      PushConstants push = { };
      push.width  = extent.width;
      push.height = extent.height;
      push.mode   = mode;

      cmd->cmdBindPipeline(DxvkCmdBuffer::ExecBuffer,
        VK_PIPELINE_BIND_POINT_COMPUTE, m_pipeline);

      cmd->bindResources(DxvkCmdBuffer::ExecBuffer,
        m_layout, descriptors.size(), descriptors.data(),
        sizeof(push), &push);

      cmd->cmdDispatch(DxvkCmdBuffer::ExecBuffer, GridWidth, GridHeight, 1u);
    }

    // --- After the dispatch: depth back to where the context left it,
    //     block buffer → transfer read
    {
      VkImageMemoryBarrier2 imageBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
      imageBarrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
      imageBarrier.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      imageBarrier.dstStageMask  = depth->info().stages;
      imageBarrier.dstAccessMask = depth->info().access;
      imageBarrier.oldLayout     = readLayout;
      imageBarrier.newLayout     = oldLayout;
      imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      imageBarrier.image         = depth->handle();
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
    cmd->track(depth, DxvkAccess::Read);
    cmd->track(m_gpuBuffer, DxvkAccess::Write);
    cmd->track(slot.buffer, DxvkAccess::Write);

    slot.mode   = mode;
    slot.width  = extent.width;
    slot.height = extent.height;
    slot.timeNs = now;
    slot.pending.store(true, std::memory_order_release);

    m_writeIndex = (m_writeIndex + 1u) % RingSize;
    m_lastSampleNs.store(now, std::memory_order_relaxed);
  }


  float DxvkStereoAutoConv::planeNearness(
          float                 convergence,
          float                 rangeMin,
          float                 rangeMax) {
    // convergence = 1 - h: the plane sits at h = 1 - c of the frame's
    // normalised range (§4).
    float c = std::clamp(convergence, 0.0f, 1.0f);
    return rangeMin + (1.0f - c) * (rangeMax - rangeMin);
  }


  void DxvkStereoAutoConv::processSlot(
          Slot&                 slot,
          uint64_t              nowNs) {
    const Block* blocks = reinterpret_cast<const Block*>(slot.buffer->mapPtr(0));

    if (!blocks)
      return;

    if (slot.mode != m_mode) {
      // A convention change invalidates every normalised value so far.
      reset();
      m_mode = slot.mode;
    }

    m_depthWidth  = slot.width;
    m_depthHeight = slot.height;

    // Robust range of the block means: p1 .. p99 (§4), so a single stray
    // block cannot stretch the normalisation.
    m_sortScratch.clear();

    for (uint32_t i = 0; i < BlockCount; i++) {
      const Block& b = blocks[i];

      if (b.validCount && b.maxNearness > 0.0f && std::isfinite(b.meanNearness))
        m_sortScratch.push_back(b.meanNearness);
    }

    u_lift_autoconv_estimate estimate = { };
    bool haveGrid = false;

    if (m_sortScratch.size() >= 2u) {
      std::sort(m_sortScratch.begin(), m_sortScratch.end());

      size_t n = m_sortScratch.size();
      size_t iLo = size_t(std::floor(0.01 * double(n - 1u)));
      size_t iHi = size_t(std::ceil (0.99 * double(n - 1u)));

      float qmin = m_sortScratch[iLo];
      float qmax = m_sortScratch[iHi];
      float range = qmax - qmin;

      // A flat frame (loading screen, a single plane) has no depth to pick.
      if (range > 1e-6f * std::max(std::abs(qmax), 1.0f)) {
        m_rangeMin = qmin;
        m_rangeMax = qmax;

        m_grid.w = GridWidth;
        m_grid.h = GridHeight;

        float inv = 1.0f / range;

        for (uint32_t i = 0; i < BlockCount; i++) {
          const Block& b = blocks[i];

          if (b.validCount && b.maxNearness > 0.0f && std::isfinite(b.meanNearness))
            m_grid.v[i] = std::clamp((b.meanNearness - qmin) * inv, 0.0f, 1.0f);
          else
            m_grid.v[i] = std::numeric_limits<float>::quiet_NaN();
        }

        haveGrid = true;
      }
    }

    if (haveGrid) {
      // Subject hysteresis: keep following the clump we follow.
      u_lift_autoconv_params params = m_params;
      params.prefer_h = m_lastEstimate.valid ? m_lastEstimate.peak_h : -1.0f;

      u_lift_autoconv_find_subject(&m_grid, nullptr, &params, &estimate);

      // Centre-weighted p2 / p98 of nearness for the disparity ceiling (§6b)
      double counts[U_LIFT_AUTOCONV_BINS];
      double wsum = 0.0;

      if (u_lift_autoconv_grid_histogram(&m_grid, nullptr, &m_params, counts, &wsum)) {
        m_farH  = u_lift_autoconv_weighted_quantile(counts, wsum, 0.02);
        m_nearH = u_lift_autoconv_weighted_quantile(counts, wsum, 0.98);
      }
    }

    if (estimate.valid)
      m_lastEstimate = estimate;

    // An invalid estimate holds the target (the filter never emits an
    // unconfident value); the measurement is still counted.
    u_lift_autoconv_filter_measure(&m_filter, &m_filterParams, &estimate, nowNs);
    m_lastMeasureNs = nowNs;
  }


  bool DxvkStereoAutoConv::poll(
          float&                dc,
          uint32_t&             mode,
          DxvkStereoAutoConvStats& stats) {
    uint64_t now = nowNs();

    // Consume every completed slot in order, oldest first, never waiting.
    for (uint32_t i = 0; i < RingSize; i++) {
      Slot& slot = m_slots[m_readIndex];

      if (!slot.pending.load(std::memory_order_acquire))
        break;

      // Still being written by the GPU (or not yet submitted): come back later.
      if (slot.buffer->isInUse(DxvkAccess::Write))
        break;

      processSlot(slot, now);

      slot.pending.store(false, std::memory_order_release);
      m_readIndex = (m_readIndex + 1u) % RingSize;
    }

    // Advance the follower every Present, whether or not a sample landed.
    float convergence = 0.0f;
    bool locked = u_lift_autoconv_filter_step(&m_filter, &m_filterParams, now, &convergence);

    uint64_t lastSample = m_lastSampleNs.load(std::memory_order_relaxed);
    bool stale = !lastSample || (now - lastSample) > m_staleNs.load(std::memory_order_relaxed);

    float plane = planeNearness(convergence, m_rangeMin, m_rangeMax);

    stats = { };
    stats.h             = 1.0f - std::clamp(convergence, 0.0f, 1.0f);
    stats.confidence    = m_filter.conf;
    stats.cuts          = m_filter.cuts;
    stats.samples       = m_lastEstimate.samples;
    stats.fast          = m_filter.fast;
    stats.locked        = locked;
    stats.stale         = stale;
    stats.rangeMin      = m_rangeMin;
    stats.rangeMax      = m_rangeMax;
    stats.planeNearness = plane;
    stats.nearNearness  = m_rangeMin + m_nearH * (m_rangeMax - m_rangeMin);
    stats.farNearness   = m_rangeMin + m_farH  * (m_rangeMax - m_rangeMin);
    stats.depthWidth    = m_depthWidth;
    stats.depthHeight   = m_depthHeight;
    stats.measurements  = m_filter.measurements;
    stats.held          = m_filter.held;

    mode = m_mode;

    // §4: d_c = qmin + (1 - c)(qmax - qmin) for reverse-Z, 1 - that for forward-Z
    switch (m_mode) {
      case ModeReverseZ: dc = plane; break;
      case ModeForwardZ: dc = 1.0f - plane; break;
      default:           dc = 0.0f; break;
    }

    return locked && !stale && m_mode != ModeUndetected;
  }

}
