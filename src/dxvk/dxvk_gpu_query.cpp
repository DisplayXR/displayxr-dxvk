#include <algorithm>
#include <utility>

#include "dxvk_cmdlist.h"
#include "dxvk_device.h"
#include "dxvk_gpu_query.h"

namespace dxvk {

  void DxvkGpuQuery::free() {
    m_allocator->freeQuery(this);
  }


  void DxvkGpuQuery::setViewCount(uint32_t viewCount) {
    // A render pass with more views than a handle owns slots would
    // make vkCmdBeginQuery / vkCmdWriteTimestamp write past the handle
    // into its neighbour. Cannot happen with the stereo view mask and
    // DxvkGpuQueryMaxViews = 2; report once and clamp if it ever does.
    if (unlikely(viewCount > m_slotCount)) {
      static bool s_warned = false;

      if (!std::exchange(s_warned, true)) {
        Logger::err(str::format("DXVK: Render pass view count ", viewCount,
          " exceeds query slot count ", m_slotCount, ", query results will be truncated"));
      }

      viewCount = m_slotCount;
    }

    m_viewCount = std::max<uint32_t>(viewCount, 1u);
  }




  DxvkQuery::DxvkQuery(
    const Rc<DxvkDevice>&             device,
          VkQueryType                 type,
          VkQueryControlFlags         flags,
          uint32_t                    index)
  : m_device(device), m_type(type), m_flags(flags), m_index(index) {

  }
  
  
  DxvkQuery::~DxvkQuery() {

  }


  DxvkGpuQueryStatus DxvkQuery::getData(DxvkQueryData& queryData) {
    queryData = DxvkQueryData();

    // Callers must ensure that no begin call is pending when
    // calling this. Given that, once the query is ended, we
    // know that no other thread will access query state.
    std::lock_guard lock(m_mutex);

    if (!m_ended)
      return DxvkGpuQueryStatus::Invalid;

    // Accumulate query data from all available queries
    DxvkGpuQueryStatus status = accumulateQueryDataLocked();

    // Treat non-precise occlusion queries as available
    // if we already know the result will be non-zero
    if ((status == DxvkGpuQueryStatus::Pending)
     && (m_type == VK_QUERY_TYPE_OCCLUSION)
     && !(m_flags & VK_QUERY_CONTROL_PRECISE_BIT)
     && (m_queryData.occlusion.samplesPassed))
      status = DxvkGpuQueryStatus::Available;

    // Write back accumulated query data if the result is useful
    if (status == DxvkGpuQueryStatus::Available)
      queryData = m_queryData;

    return status;
  }


  void DxvkQuery::begin() {
    std::lock_guard lock(m_mutex);
    m_queries.clear();
    m_queryData = { };
    m_ended = false;
  }


  void DxvkQuery::end() {
    std::lock_guard lock(m_mutex);
    m_ended = true;
  }


  void DxvkQuery::addGpuQuery(Rc<DxvkGpuQuery> query) {
    // Already accumulate available queries here in case
    // we already allocated a large number of queries
    std::lock_guard lock(m_mutex);

    if (m_queries.size() >= m_queries.EmbeddedCapacity)
      accumulateQueryDataLocked();

    m_queries.push_back(std::move(query));
  }


  DxvkGpuQueryStatus DxvkQuery::accumulateQueryDataForGpuQueryLocked(
    const Rc<DxvkGpuQuery>&           query) {
    auto vk = m_device->vkd();

    // Inside a multiview render pass the query wrote one result per
    // view into consecutive slots; read all of them. The view count is
    // published under the virtual query's lock before the handle is
    // attached, so it is stable here.
    std::array<DxvkQueryData, DxvkGpuQueryMaxViews> tmpData = { };

    std::pair<VkQueryPool, uint32_t> handle = query->getQuery();
    uint32_t viewCount = query->getViewCount();

    // Without the WAIT and PARTIAL bits, Vulkan returns VK_NOT_READY if
    // any of the requested queries is unavailable, so the result is only
    // consumed once every slot of the query is available.
    VkResult result = vk->vkGetQueryPoolResults(
      vk->device(), handle.first, handle.second, viewCount,
      sizeof(DxvkQueryData) * viewCount, tmpData.data(),
      sizeof(DxvkQueryData), VK_QUERY_RESULT_64_BIT);

    if (result == VK_NOT_READY)
      return DxvkGpuQueryStatus::Pending;
    else if (result != VK_SUCCESS)
      return DxvkGpuQueryStatus::Failed;

    // Add numbers to the destination structure. Counters are summed
    // over all views, a timestamp is the same instant for every view
    // so the first slot is sufficient.
    switch (m_type) {
      case VK_QUERY_TYPE_OCCLUSION:
        for (uint32_t i = 0; i < viewCount; i++)
          m_queryData.occlusion.samplesPassed += tmpData[i].occlusion.samplesPassed;
        break;

      case VK_QUERY_TYPE_TIMESTAMP:
        m_queryData.timestamp.time = tmpData[0].timestamp.time;
        break;

      case VK_QUERY_TYPE_PIPELINE_STATISTICS:
        for (uint32_t i = 0; i < viewCount; i++) {
          m_queryData.statistic.iaVertices       += tmpData[i].statistic.iaVertices;
          m_queryData.statistic.iaPrimitives     += tmpData[i].statistic.iaPrimitives;
          m_queryData.statistic.vsInvocations    += tmpData[i].statistic.vsInvocations;
          m_queryData.statistic.gsInvocations    += tmpData[i].statistic.gsInvocations;
          m_queryData.statistic.gsPrimitives     += tmpData[i].statistic.gsPrimitives;
          m_queryData.statistic.clipInvocations  += tmpData[i].statistic.clipInvocations;
          m_queryData.statistic.clipPrimitives   += tmpData[i].statistic.clipPrimitives;
          m_queryData.statistic.fsInvocations    += tmpData[i].statistic.fsInvocations;
          m_queryData.statistic.tcsPatches       += tmpData[i].statistic.tcsPatches;
          m_queryData.statistic.tesInvocations   += tmpData[i].statistic.tesInvocations;
          m_queryData.statistic.csInvocations    += tmpData[i].statistic.csInvocations;
        }
        break;
      
      case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT:
        for (uint32_t i = 0; i < viewCount; i++) {
          m_queryData.xfbStream.primitivesWritten += tmpData[i].xfbStream.primitivesWritten;
          m_queryData.xfbStream.primitivesNeeded  += tmpData[i].xfbStream.primitivesNeeded;
        }
        break;
      
      default:
        Logger::err(str::format("DXVK: Unhandled query type: ", m_type));
        return DxvkGpuQueryStatus::Invalid;
    }
    
    return DxvkGpuQueryStatus::Available;
  }


  DxvkGpuQueryStatus DxvkQuery::accumulateQueryDataLocked() {
    DxvkGpuQueryStatus status = DxvkGpuQueryStatus::Available;

    // Process available queries and return them to the
    // allocator if possible. This may help reduce the
    // number of Vulkan queries in flight.
    size_t queriesAvailable = 0;

    while (queriesAvailable < m_queries.size()) {
      status = accumulateQueryDataForGpuQueryLocked(m_queries[queriesAvailable]);

      if (status != DxvkGpuQueryStatus::Available)
        break;

      queriesAvailable += 1;
    }

    if (queriesAvailable) {
      for (size_t i = queriesAvailable; i < m_queries.size(); i++)
        m_queries[i - queriesAvailable] = m_queries[i];

      m_queries.resize(m_queries.size() - queriesAvailable);
    }

    return status;
  }
  
  
  
  
  DxvkGpuQueryAllocator::DxvkGpuQueryAllocator(
          DxvkDevice*                 device,
          VkQueryType                 queryType,
          uint32_t                    queryPoolSize)
  : m_device        (device),
    m_queryType     (queryType),
    m_queryPoolSize (queryPoolSize) {

  }

  
  DxvkGpuQueryAllocator::~DxvkGpuQueryAllocator() {
    auto vk = m_device->vkd();

    for (auto& p : m_pools) {
      vk->vkDestroyQueryPool(vk->device(), p.pool, nullptr);
      delete[] p.queries;
    }
  }

  
  Rc<DxvkGpuQuery> DxvkGpuQueryAllocator::allocQuery() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (!m_free)
      createQueryPool();

    return std::exchange(m_free, m_free->m_next);
  }


  void DxvkGpuQueryAllocator::freeQuery(DxvkGpuQuery* query) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    query->m_next = std::exchange(m_free, query);
  }


  void DxvkGpuQueryAllocator::createQueryPool() {
    auto vk = m_device->vkd();

    // Each handle owns DxvkGpuQueryMaxViews consecutive slots, so the
    // Vulkan pool is that much larger than the number of handles.
    VkQueryPoolCreateInfo info = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    info.queryType  = m_queryType;
    info.queryCount = m_queryPoolSize * DxvkGpuQueryMaxViews;

    if (m_queryType == VK_QUERY_TYPE_PIPELINE_STATISTICS) {
      info.pipelineStatistics
        = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT
        | VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT
        | VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
    }

    VkQueryPool queryPool = VK_NULL_HANDLE;

    if (vk->vkCreateQueryPool(vk->device(), &info, nullptr, &queryPool)) {
      Logger::err(str::format("DXVK: Failed to create query pool (", m_queryType, "; ", info.queryCount, ")"));
      return;
    }

    auto& pool = m_pools.emplace_back();
    pool.pool = queryPool;
    pool.queries = new DxvkGpuQuery [m_queryPoolSize];

    for (uint32_t i = 0; i < m_queryPoolSize; i++) {
      auto& query = pool.queries[i];
      query.m_allocator = this;
      query.m_pool = queryPool;
      query.m_index = i * DxvkGpuQueryMaxViews;
      query.m_slotCount = DxvkGpuQueryMaxViews;
      query.m_viewCount = 1u;

      if (i + 1u < m_queryPoolSize)
        query.m_next = &pool.queries[i + 1u];
    }

    m_free = &pool.queries[0u];
  }




  // Sizes are query handles per pool; every handle owns
  // DxvkGpuQueryMaxViews slots, so the Vulkan pools are larger.
  DxvkGpuQueryPool::DxvkGpuQueryPool(DxvkDevice* device)
  : m_occlusion(device, VK_QUERY_TYPE_OCCLUSION,                     16384),
    m_statistic(device, VK_QUERY_TYPE_PIPELINE_STATISTICS,           1024),
    m_timestamp(device, VK_QUERY_TYPE_TIMESTAMP,                     1024),
    m_xfbStream(device, VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT, 1024) {
    
  }
  

  DxvkGpuQueryPool::~DxvkGpuQueryPool() {

  }

  
  Rc<DxvkGpuQuery> DxvkGpuQueryPool::allocQuery(VkQueryType type) {
    switch (type) {
      case VK_QUERY_TYPE_OCCLUSION:
        return m_occlusion.allocQuery();
      case VK_QUERY_TYPE_PIPELINE_STATISTICS:
        return m_statistic.allocQuery();
      case VK_QUERY_TYPE_TIMESTAMP:
        return m_timestamp.allocQuery();
      case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT:
        return m_xfbStream.allocQuery();
      default:
        Logger::err(str::format("DXVK: Unhandled query type: ", type));
        return nullptr;
    }
  }




  DxvkGpuQueryManager::DxvkGpuQueryManager(DxvkGpuQueryPool& pool)
  : m_pool(&pool) {

  }

  
  DxvkGpuQueryManager::~DxvkGpuQueryManager() {

  }


  void DxvkGpuQueryManager::enableQuery(
    const Rc<DxvkCommandList>&  cmd,
    const Rc<DxvkQuery>&        query,
          uint32_t              viewCount) {
    query->begin();

    uint32_t index = getQueryTypeIndex(query->type(), query->index());

    m_activeQueries[index].queries.push_back(query);

    if (m_activeTypes & getQueryTypeBit(query->type()))
      restartQueries(cmd, query->type(), query->index(), viewCount);
  }

  
  void DxvkGpuQueryManager::disableQuery(
    const Rc<DxvkCommandList>&  cmd,
    const Rc<DxvkQuery>&        query,
          uint32_t              viewCount) {
    uint32_t index = getQueryTypeIndex(query->type(), query->index());

    for (auto& q : m_activeQueries[index].queries) {
      if (q == query) {
        q = std::move(m_activeQueries[index].queries.back());
        m_activeQueries[index].queries.pop_back();
        break;
      }
    }

    if (m_activeTypes & getQueryTypeBit(query->type()))
      restartQueries(cmd, query->type(), query->index(), viewCount);

    query->end();
  }


  void DxvkGpuQueryManager::writeTimestamp(
    const Rc<DxvkCommandList>&  cmd,
    const Rc<DxvkQuery>&        query,
          uint32_t              viewCount) {
    Rc<DxvkGpuQuery> q = m_pool->allocQuery(query->type());

    // Inside a multiview render pass the timestamp is written to
    // viewCount consecutive slots. Publish that before the handle
    // becomes visible to the virtual query.
    q->setViewCount(viewCount);

    query->begin();
    query->addGpuQuery(q);
    query->end();

    std::pair<VkQueryPool, uint32_t> handle = q->getQuery();

    cmd->resetQuery(handle.first, handle.second, q->getSlotCount());

    cmd->cmdWriteTimestamp(DxvkCmdBuffer::ExecBuffer,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      handle.first, handle.second);

    cmd->track(std::move(q));
  }


  void DxvkGpuQueryManager::beginQueries(
    const Rc<DxvkCommandList>&  cmd,
          VkQueryType           type,
          uint32_t              viewCount) {
    m_activeTypes |= getQueryTypeBit(type);

    if (likely(type != VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT)) {
      restartQueries(cmd, type, 0, viewCount);
    } else {
      for (uint32_t i = 0; i < 4; i++)
        restartQueries(cmd, type, i, viewCount);
    }
  }

    
  void DxvkGpuQueryManager::endQueries(
    const Rc<DxvkCommandList>&  cmd,
          VkQueryType           type) {
    m_activeTypes &= ~getQueryTypeBit(type);

    // The type is inactive, so this only ends the
    // GPU queries and the view count is irrelevant.
    if (likely(type != VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT)) {
      restartQueries(cmd, type, 0, 1u);
    } else {
      for (uint32_t i = 0; i < 4; i++)
        restartQueries(cmd, type, i, 1u);
    }
  }


  void DxvkGpuQueryManager::restartQueries(
    const Rc<DxvkCommandList>&  cmd,
          VkQueryType           type,
          uint32_t              index,
          uint32_t              viewCount) {
    auto& array = m_activeQueries[getQueryTypeIndex(type, index)];

    // End active GPU query for the given type and index
    if (array.gpuQuery) {
      auto handle = array.gpuQuery->getQuery();

      if (type == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT)
        cmd->cmdEndQueryIndexed(handle.first, handle.second, index);
      else
        cmd->cmdEndQuery(handle.first, handle.second);

      array.gpuQuery = nullptr;
    }

    // If the query type is still active, allocate, reset and begin
    // a new GPU query and assign it to all virtual queries.
    if ((m_activeTypes & getQueryTypeBit(type)) && !array.queries.empty()) {
      array.gpuQuery = m_pool->allocQuery(type);
      auto handle = array.gpuQuery->getQuery();

      // Inside a multiview render pass, beginning the query writes one
      // result per view into consecutive slots. Record how many slots
      // to read back before attaching the handle to any virtual query.
      array.gpuQuery->setViewCount(viewCount);

      // If any active occlusion query has the precise flag set, we need
      // to respect it, otherwise just use a regular occlusion query.
      VkQueryControlFlags flags = 0u;

      for (const auto& q : array.queries) {
        flags |= q->flags();
        q->addGpuQuery(array.gpuQuery);
      }

      // Actually reset all owned slots and begin the query
      cmd->resetQuery(handle.first, handle.second,
        array.gpuQuery->getSlotCount());

      if (type == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT)
        cmd->cmdBeginQueryIndexed(handle.first, handle.second, flags, index);
      else
        cmd->cmdBeginQuery(handle.first, handle.second, flags);

      cmd->track(array.gpuQuery);
    }
  }


  uint32_t DxvkGpuQueryManager::getQueryTypeBit(
          VkQueryType           type) {
    return 1u << getQueryTypeIndex(type, 0u);
  }


  uint32_t DxvkGpuQueryManager::getQueryTypeIndex(
          VkQueryType           type,
          uint32_t              index) {
    switch (type) {
      case VK_QUERY_TYPE_OCCLUSION:                     return 0u;
      case VK_QUERY_TYPE_PIPELINE_STATISTICS:           return 1u;
      case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT: return 2u + index;
      default:                                          return 0u;
    }
  }

}
