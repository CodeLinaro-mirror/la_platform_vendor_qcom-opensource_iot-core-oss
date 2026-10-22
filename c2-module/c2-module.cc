/*
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted (subject to the limitations in the
 * disclaimer below) provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *
 *     * Redistributions in binary form must reproduce the above
 *       copyright notice, this list of conditions and the following
 *       disclaimer in the documentation and/or other materials provided
 *       with the distribution.
 *
 *     * Neither the name of Qualcomm Innovation Center, Inc. nor the names of its
 *       contributors may be used to endorse or promote products derived
 *       from this software without specific prior written permission.
 *
 * NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE
 * GRANTED BY THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT
 * HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE
 * GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER
 * IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "c2-module.h"

#include <dlfcn.h>
#include <sstream>
#include <map>

#include <C2PlatformSupport.h>
#include <util/C2InterfaceUtils.h>
#if !defined(ANDROID)
#include <C2AllocatorGBM.h>
#endif // !ANDROID

#define MAX_CIRCLE_POOL_BUFS      (16)

#define ALIGN(num, to) (((num) + (to - 1)) & (~(to - 1)))

std::shared_ptr<QC2ComponentStoreFactory> C2Factory::factory_video_ = nullptr;
std::shared_ptr<QC2ComponentStoreFactory> C2Factory::factory_audio_ = nullptr;
std::mutex C2Factory::lock_;

template<typename ...Args> std::runtime_error Exception(Args&&... args) {

  std::stringstream s;
  ((s << std::forward<Args>(args)), ...);
  return std::runtime_error(s.str());
}

std::shared_ptr<C2GraphicBlock> C2GraphicMemory::Fetch(uint32_t width,
                                                       uint32_t height,
                                                       C2PixelFormat format,
                                                       bool isheic) {

  if (width == 0 || height == 0) {
    throw Exception("One or more dimensions are 0 !");
  }

  uint32_t fmt = 0;
  C2MemoryUsage usage = { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE };
  std::shared_ptr<C2GraphicBlock> block;

#if !defined(ANDROID)
  switch (format) {
    case C2PixelFormat::kNV12:
      fmt = isheic ? GBM_FORMAT_IMPLEMENTATION_DEFINED : GBM_FORMAT_NV12;
      if (isheic) {
#ifdef GBM_BO_USAGE_PRIVATE_HEIF
        usage.expected |= GBM_BO_USAGE_PRIVATE_HEIF;
#else
        throw Exception("HEIF is not supported in GBM!");
#endif // GBM_BO_USAGE_PRIVATE_HEIF
      }
      break;
    case C2PixelFormat::kNV12UBWC:
      fmt = GBM_FORMAT_NV12;
      usage.expected |= GBM_BO_USAGE_UBWC_ALIGNED_QTI;
      break;
    case C2PixelFormat::kP010:
      fmt = GBM_FORMAT_YCbCr_420_P010_VENUS;
      break;
    case C2PixelFormat::kTP10UBWC:
      fmt = GBM_FORMAT_YCbCr_420_TP10_UBWC;
      usage.expected |= GBM_BO_USAGE_UBWC_ALIGNED_QTI;
      break;
    default:
      throw Exception("Failed to create C2Buffer! Unsupported format!");
  }
#else // !ANDROID
    fmt = static_cast<uint32_t>(format);
#endif // ANDROID

  auto status = pool_->fetchGraphicBlock(width, height, fmt, usage, &block);
  if (status != C2_OK) {
    throw Exception("Unable to create graphic block, error: ", status, " !");
  }

  return block;
}

std::shared_ptr<C2LinearBlock> C2LinearMemory::Fetch(uint32_t size) {

  if (size == 0) {
    throw Exception("Size is 0 !");
  }

  uint32_t capacity = ALIGN(size, 4096);
  C2MemoryUsage usage = { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE };
  std::shared_ptr<C2LinearBlock> block;

  auto status = pool_->fetchLinearBlock(capacity, usage, &block);
  if (status != C2_OK) {
    throw Exception("Unable to create linear block, error: ", status, " !");
  }

  return block;
}

C2Module::C2Module (std::shared_ptr<C2Component>& component, C2ModeType mode,
                    std::shared_ptr<C2ParamReflector>& reflector)
    : component_(component),
      state_(State::kCreated),
      mode_(mode),
      notifier_(nullptr),
      reflector_(reflector) {

  // Get local pointer to the underlying component interface.
  interface_ = std::shared_ptr<C2ComponentInterface>(component_->intf());
}

C2Module::~C2Module () { }

c2_status_t C2Module::Initialize(std::shared_ptr<IC2Notifier>& notifier,
    C2Module::PoolType pool_type) {

  std::lock_guard<std::mutex> lk(lock_);
  auto listener = std::make_shared<C2Listener> (this);

  auto status = component_->setListener_vb (listener, C2_MAY_BLOCK);
  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to set events listener, error ", status, "!");
  }

  if (!notifier) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Invalid notifier argument!");
  }

  param_descriptors_.clear();

  std::vector<std::shared_ptr<C2ParamDescriptor>> descriptors;
  status = interface_->querySupportedParams_nb(&descriptors);

  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to query supported parameters, error ", status, "!");
  }

  for (const auto& descriptor : descriptors) {
    if (descriptor->isReadOnly())
      continue;

    if (descriptor->index() & C2Param::CoreIndex::IS_REQUEST_FLAG)
      continue;

    std::string name = descriptor->name();

    if (descriptor->index().isVendor())
      name = "vendor." + name;

    param_descriptors_.emplace(name, descriptor);
  }

  notifier_ = notifier;
  state_ = State::kIdle;

#if (CODEC2_CONFIG_VERSION_MAJOR == 2)
  C2Allocator::id_t pool_id;
  bool is_graphic_pool = false;

  // Default pool type option
  switch (mode_) {
    case C2ModeType::kVideoEncode:
      pool_id = C2AllocatorStore::LINEAR_NON_CONTIGUOUS;
      is_graphic_pool = false;
      break;
    case C2ModeType::kVideoDecode:
      pool_id = C2AllocatorStore::GRAPHIC_NON_CONTIGUOUS;
      is_graphic_pool = true;
      break;
    case C2ModeType::kAudioEncode:
    case C2ModeType::kAudioDecode:
      // Output buffer pool for audio is not properly supported.
    default:
      return C2_OK;
  }
  std::shared_ptr<C2BlockPool> pool;

  // Update pool type via input
  switch (pool_type) {
    case C2Module::PoolType::kUnspecified:
      break;
    case C2Module::PoolType::kDefaultLinear:
      pool_id = C2AllocatorStore::DEFAULT_LINEAR;
      is_graphic_pool = false;
      break;
    case C2Module::PoolType::kDefaultGraphic:
      pool_id = C2AllocatorStore::DEFAULT_GRAPHIC;
      is_graphic_pool = true;
      break;
    case C2Module::PoolType::kLinearContiguous:
      pool_id = C2AllocatorStore::LINEAR_CONTIGUOUS;
      is_graphic_pool = false;
      break;
    case C2Module::PoolType::kLinearNonContiguous:
      pool_id = C2AllocatorStore::LINEAR_NON_CONTIGUOUS;
      is_graphic_pool = false;
      break;
    case C2Module::PoolType::kGraphicContiguous:
      pool_id = C2AllocatorStore::GRAPHIC_CONTIGUOUS;
      is_graphic_pool = true;
      break;
    case C2Module::PoolType::kGraphicNonContiguous:
      pool_id = C2AllocatorStore::GRAPHIC_NON_CONTIGUOUS;
      is_graphic_pool = true;
      break;
    default:
      break;
  }

  status = ::android::CreateCodec2BlockPool(pool_id, component_, &pool);

  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Unable to create output block pool, error: ", status, "!");
  }

  C2BlockPool::local_id_t id;
  if (is_graphic_pool) {
    graphic_mem_ = std::make_shared<C2GraphicMemory>(pool);
    id = graphic_mem_->GetLocalId();
  } else {
    linear_mem_ = std::make_shared<C2LinearMemory>(pool);
    id = linear_mem_->GetLocalId();
  }

  // Register the buffer pool ID so that it is used by the component.
  auto pools = C2PortBlockPoolsTuning::output::AllocUnique({id});
  auto param = C2Param::Copy(*pools);

  std::vector<std::unique_ptr<C2SettingResult>> failures;
  status = interface_->config_vb ({param.get()}, C2_MAY_BLOCK, &failures);

  if ((status != C2_OK) || !failures.empty()) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to set parameter, error ", status, "!");
  }
#endif // CODEC2_CONFIG_VERSION_MAJOR

  return C2_OK;
}

std::shared_ptr<C2GraphicMemory> C2Module::GetGraphicMemory() {

  std::lock_guard<std::mutex> lk(lock_);

  if (!graphic_mem_) {
    std::shared_ptr<C2BlockPool> pool;

    auto status = ::android::GetCodec2BlockPool(
        C2AllocatorStore::DEFAULT_GRAPHIC, component_, &pool);

    if (status != C2_OK) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Unable to get graphic block pool, error: ", status, "!");
    }

    graphic_mem_ = std::make_shared<C2GraphicMemory>(pool);
  }

  return graphic_mem_;
}

std::shared_ptr<C2LinearMemory> C2Module::GetLinearMemory() {

  std::lock_guard<std::mutex> lk(lock_);

  if (!linear_mem_) {
    std::shared_ptr<C2BlockPool> pool;

    auto status = ::android::GetCodec2BlockPool(
        C2AllocatorStore::DEFAULT_LINEAR, component_, &pool);

    if (status != C2_OK) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Unable to get linear block pool, error: ", status, "!");
    }

    linear_mem_ = std::make_shared<C2LinearMemory>(pool);
  }

  return linear_mem_;
}

#if defined(ENABLE_AUDIO_PLUGINS)
#if (CODEC2_CONFIG_VERSION_MAJOR == 2 && CODEC2_CONFIG_VERSION_MINOR >= 3)
std::shared_ptr<qc2audio::QC2LinearBufferPool>
#else
std::shared_ptr<qc2audio::QC2BufferCirclePools>
#endif // (CODEC2_CONFIG_VERSION_MAJOR == 2 && CODEC2_CONFIG_VERSION_MINOR >= 3)
C2Module::GetLinearBufferPool(uint32_t size) {

  std::lock_guard<std::mutex> lk(lock_);

  if (!linear_buffer_pool_) {
    std::shared_ptr<C2BlockPool> pool;

    auto status = ::android::GetCodec2BlockPool(
        C2AllocatorStore::DEFAULT_LINEAR, component_, &pool);

    if (status != C2_OK) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Unable to get linear block pool, error: ", status, "!");
    }

#if (CODEC2_CONFIG_VERSION_MAJOR == 2 && CODEC2_CONFIG_VERSION_MINOR >= 3)
    linear_buffer_pool_ =
        std::make_shared<qc2audio::QC2LinearBufferPool>(pool,
        C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE);
#else
    std::shared_ptr<qc2audio::QC2LinearBufferPool> linear_pool =
        std::make_unique<qc2audio::QC2LinearBufferPool>(pool,
        C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE);
    linear_pool->setBufferSize(size);

    linear_buffer_pool_ =
        std::make_shared<qc2audio::QC2BufferCirclePools>(
        MAX_CIRCLE_POOL_BUFS, linear_pool);
#endif // (CODEC2_CONFIG_VERSION_MAJOR == 2 && CODEC2_CONFIG_VERSION_MINOR >= 3)
  }

#if (CODEC2_CONFIG_VERSION_MAJOR == 2 && CODEC2_CONFIG_VERSION_MINOR >= 3)
  linear_buffer_pool_->setBufferSize(size);
#endif

  return linear_buffer_pool_;
}
#endif //ENABLE_AUDIO_PLUGINS

std::unique_ptr<C2Param> C2Module::QueryParam(C2Param::Index index) {

  std::vector<std::unique_ptr<C2Param>> params;
  auto status = interface_->query_vb({}, {index}, C2_MAY_BLOCK, &params);

  if ((status != C2_OK) || params.empty()) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to query parameter, error ", status, "!");
  }

  return std::move(params.at(0));
}

c2_status_t C2Module::SetParam(std::unique_ptr<C2Param>& param) {

  std::vector<std::unique_ptr<C2SettingResult>> failures;
  auto status = interface_->config_vb ({param.get()}, C2_MAY_BLOCK, &failures);

  if ((status != C2_OK) || !failures.empty()) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to set parameter, error ", status, "!");
  }

  return C2_OK;
}

c2_status_t C2Module::UpdateParam(const std::string& name,
    const std::map<std::string, std::any>& payload) {

  auto descriptor = param_descriptors_.find(name);
  if (descriptor == param_descriptors_.end()) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Unsupported parameter: ", name.c_str(), "!");
  }

  std::unique_ptr<C2Param> param = QueryParam(descriptor->second->index());

  std::map<std::string, C2FieldUtils::Info> fields;

  for (const C2FieldUtils::Info& info : C2FieldUtils::enumerateFields(*param, reflector_)) {
    if (info.type() & C2FieldDescriptor::STRUCT_FLAG)
      continue;

    std::string path = info.name();
    bool nested_flex = false;

    for (C2FieldUtils::Info parent = info.parent(); parent; parent = parent.parent()) {
      nested_flex |= parent.isFlexible();
      path = parent.name() + "." + path;
    }

    // Info shares its state with the enumerateFields() iterator, which is
    // modified in place on increment. enumerateCousins() with level 0 returns
    // a deep copy of the field alone.
    if (!nested_flex)
      fields.emplace(path, *C2FieldUtils::enumerateCousins(info, 0).begin());
  }

  for (const auto& [key, val] : payload) {
    auto field = fields.find(key);
    if (field == fields.end()) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Parameter[", name.c_str(), "]: Invalid field: ", key.c_str(), "!");
    }

    const C2FieldUtils::Info& info = field->second;

    std::vector<uint8_t> value;

    if (!AnyToBytes(val, info.type(), info.size(), value)) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Parameter[", name.c_str(), "]: Invalid value for field: ",
          key.c_str(), "!");
    }

    size_t count = value.size() / info.size();

    if (info.isFlexible() && (count != info.extent())) {
      size_t size = param->size() - info.arraySize() + value.size();

      if (size > std::numeric_limits<uint32_t>::max()) {
        throw Exception("Component[", interface_->getName().c_str(), "]: "
            "Parameter[", name.c_str(), "]: Value too large for field: ",
            key.c_str(), "!");
      }

      param = AllocParam(param->index(), size, param.get());
      if (param == nullptr) {
        throw Exception("Component[", interface_->getName().c_str(), "]: "
            "Parameter[", name.c_str(), "]: Failed to allocate parameter!");
      }
    } else if (count > info.extent()) {
      throw Exception("Component[", interface_->getName().c_str(), "]: "
          "Parameter[", name.c_str(), "]: Too many values for field: ",
          key.c_str(), "!");
    }

    uint8_t *dst = reinterpret_cast<uint8_t*>(param.get()) + info.arrayOffset();

    if (info.type() == C2FieldDescriptor::STRING)
      memset(dst, 0, info.isFlexible() ? value.size() : info.arraySize());

    if (!value.empty())
      memcpy(dst, value.data(), value.size());
  }

  return SetParam(param);
}

c2_status_t C2Module::Start() {

  std::lock_guard<std::mutex> lk(lock_);

  if (state_ == State::kCreated) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Start failed! Not initialized!");
  } else if (state_ == State::kError) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Start failed! Codec2 is in error state!");
  } else if (state_ == State::kRunning) {
    return C2_OK;
  }

  auto status = component_->start();
  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Start failed, error ", status, "!");
  }

  state_ = State::kRunning;
  return C2_OK;
}

c2_status_t C2Module::Stop() {

  std::lock_guard<std::mutex> lk(lock_);

  if (state_ == State::kCreated) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Stop failed! Not initialized!");
  } else if (state_ == State::kError) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Stop failed! Codec2 is in error state!");
  } else if (state_ == State::kIdle) {
    return C2_OK;
  }

  auto status = component_->stop();
  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Stop failed, error ", status, "!");
  }

  state_ = State::kIdle;
  return C2_OK;
}

c2_status_t C2Module::Flush(C2Component::flush_mode_t mode) {

  std::lock_guard<std::mutex> lk(lock_);

  if (state_ == State::kCreated) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Flush failed! Not initialized!");
  } else if (state_ == State::kError) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Flush failed! Codec2 is in error state!");
  } else if (state_ == State::kIdle) {
    return C2_OK;
  }

  std::list<std::unique_ptr<C2Work>> witems;
  auto status = component_->flush_sm(mode, &witems);

  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Flush failed, error ", status, "!");
  }

  HandleWorkDone(std::move(witems));
  return C2_OK;
}

c2_status_t C2Module::Drain(C2Component::drain_mode_t mode) {

  std::lock_guard<std::mutex> lk(lock_);

  if (state_ == State::kCreated) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Drain failed! Not initialized!");
  } else if (state_ == State::kError) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Drain failed! Codec2 is in error state!");
  } else if (state_ == State::kIdle) {
    return C2_OK;
  }

  auto status = component_->drain_nb(mode);
  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Drain failed, error ", status, "!");
  }

  return C2_OK;
}

c2_status_t C2Module::Queue(std::shared_ptr<C2Buffer>& buffer,
                                  std::list<std::unique_ptr<C2Param>>& settings,
                                  uint64_t index, uint64_t timestamp,
                                  uint32_t flags) {

  std::lock_guard<std::mutex> lk(lock_);

  if (state_ == State::kCreated) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Queue failed! Not initialized!");
  } else if (state_ == State::kError) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Queue failed! Codec2 is in error state!");
  } else if (state_ != State::kRunning) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Queue failed! Not in running state!");
  }

  std::unique_ptr<C2Work> work = std::make_unique<C2Work> ();

  work->input.ordinal.frameIndex = index;
  work->input.ordinal.timestamp = timestamp;
  work->input.flags = static_cast<C2FrameData::flags_t>(flags);
  work->input.buffers.emplace_back(buffer);

  auto worklet = std::make_unique<C2Worklet>();

  for (; !settings.empty(); settings.pop_front()) {
    std::unique_ptr<C2Param>& param = settings.front();
    worklet->tunings.push_back(
        std::unique_ptr<C2Tuning>(reinterpret_cast<C2Tuning*>(param.release())));
  }

  work->worklets.emplace_back(std::move(worklet));

  std::list<std::unique_ptr<C2Work>> witems;
  witems.push_back(std::move(work));

  auto status = component_->queue_nb (&witems);
  if (status != C2_OK) {
    throw Exception("Component[", interface_->getName().c_str(), "]: "
        "Failed to queue work items, error ", status, "!");
  }

  return C2_OK;
}

void C2Module::HandleWorkDone(std::list<std::unique_ptr<C2Work>> witems) {

  while (!witems.empty()) {
    std::unique_ptr<C2Work> work = std::move(witems.front());
    witems.pop_front();

    if (!work || work->worklets.empty()) {
      // No work item or empty worklets, skip.
      continue;
    }

    const std::unique_ptr<C2Worklet>& worklet = work->worklets.front();
    C2FrameData::flags_t flags = worklet->output.flags;

    if (flags & C2FrameData::FLAG_END_OF_STREAM) {
      notifier_->EventHandler(C2EventType::kEOS, nullptr);
      continue;
    }

    if (flags & C2FrameData::FLAG_DROP_FRAME ||
        flags & C2FrameData::FLAG_DISCARD_FRAME ||
        (worklet->output.buffers.empty() && (flags == 0))) {
      uint64_t index = worklet->output.ordinal.frameIndex.peeku();
      notifier_->EventHandler(C2EventType::kDrop, &index);
      continue;
    }

    // Process the worklets.
    if (work->workletsProcessed > 0 && !worklet->output.buffers.empty()) {
      auto buffer = worklet->output.buffers[0];
      uint64_t index = worklet->output.ordinal.frameIndex.peeku();
      uint64_t timestamp = worklet->output.ordinal.timestamp.peeku();

      notifier_->FrameAvailable(buffer, index, timestamp, flags);
    }
  }
}

void C2Module::HandleTripped(
    std::vector<std::shared_ptr<C2SettingResult>> results) {

  // Not implemented.
}

void C2Module::HandleError(uint32_t error) {
  state_ = State::kError;
  notifier_->EventHandler(C2EventType::kError, &error);
}

bool C2Module::AnyToBytes(const std::any& value, C2FieldDescriptor::type_t type,
    uint32_t size, std::vector<uint8_t>& bytes) {

  if (size == 0)
    return false;

  switch (type) {
    case C2FieldDescriptor::STRING: {
      auto v = std::any_cast<std::string>(&value);
      if (size != 1 || v == nullptr)
        return false;

      bytes.assign(v->begin(), v->end());

      if (bytes.empty() || bytes.back() != 0)
        bytes.push_back(0);

      return true;
    }
    case C2FieldDescriptor::BLOB: {
      auto v = std::any_cast<std::vector<uint8_t>>(&value);
      if (size != 1 || v == nullptr)
        return false;

      bytes = *v;
      return true;
    }
    case C2FieldDescriptor::FLOAT: {
      auto v = std::any_cast<float>(&value);
      if (size != sizeof(float) || v == nullptr)
        return false;

      bytes.resize(size);
      memcpy(bytes.data(), v, size);
      return true;
    }
    default:
      break;
  }

  // Integer types: read the std::any as a 64-bit value, then range check
  // and narrow it to the native type.
  int64_t integer;

  if (auto v = std::any_cast<int32_t>(&value))
    integer = *v;
  else if (auto v = std::any_cast<uint32_t>(&value))
    integer = *v;
  else if (auto v = std::any_cast<int64_t>(&value))
    integer = *v;
  else if (auto v = std::any_cast<uint64_t>(&value))
    integer = static_cast<int64_t>(*v);
  else
    return false;

  auto write = [&](auto tag) -> bool {
    using T = decltype(tag);

    if (size != sizeof(T) ||
        integer < static_cast<int64_t>(std::numeric_limits<T>::min()) ||
        integer > static_cast<int64_t>(std::numeric_limits<T>::max()))
      return false;

    T native = static_cast<T>(integer);
    bytes.resize(size);
    memcpy(bytes.data(), &native, sizeof(native));
    return true;
  };

  switch (type) {
    case C2FieldDescriptor::INT32:
      return write(int32_t{});
    case C2FieldDescriptor::UINT32:
    case C2FieldDescriptor::CNTR32:
      return write(uint32_t{});
    case C2FieldDescriptor::INT64:
      return write(int64_t{});
    case C2FieldDescriptor::UINT64:
    case C2FieldDescriptor::CNTR64:
      return write(uint64_t{});
    default:
      return false;
  }
}

std::unique_ptr<C2Param> C2Module::AllocParam(C2Param::Index index,
    uint32_t size, const C2Param* source) {

  if (size < sizeof (C2Param)) {
    return nullptr;
  }

  void *memory = ::operator new (size, std::nothrow);
  if (memory == nullptr) {
    return nullptr;
  }

  memset (memory, 0, size);

  const uint32_t header[2] = { size, static_cast<uint32_t>(index) };
  memcpy (memory, header, sizeof (header));

  if ((source != nullptr) && (source->size () > sizeof (C2Param))) {
    uint32_t payload = std::min (
        static_cast<uint32_t>(source->size ()), size) - sizeof (C2Param);

    memcpy (reinterpret_cast<uint8_t*>(memory) + sizeof (C2Param),
        reinterpret_cast<const uint8_t*>(source) + sizeof (C2Param), payload);
  }

  C2Param *param = C2Param::From (memory, size);
  if (param == nullptr) {
    ::operator delete (memory);
    return nullptr;
  }

  return std::unique_ptr<C2Param> (param);
}

C2Module* C2Factory::GetModule(std::string name, C2ModeType mode) {

  std::lock_guard<std::mutex> lk(C2Factory::lock_);

  bool is_audio =
      mode == C2ModeType::kAudioEncode ||
      mode == C2ModeType::kAudioDecode;

  // Initialize Codec2 Store Factory.
  if ((is_audio && !factory_audio_) || (!is_audio && !factory_video_)) {
    const char* dll_lib = is_audio ?
        "libqc2audio_core.so" :
        "libqcodec2_core.so";
    const char* method = is_audio ?
        "QC2AudioComponentStoreFactoryGetter" :
        "QC2ComponentStoreFactoryGetter";

    void* handle = dlopen(dll_lib, RTLD_NOW);
    if (!handle) {
      throw std::runtime_error("dlopen failed, error: " + std::string(dlerror()));
    }

    auto FactoryGetter = (QC2ComponentStoreFactoryGetter_t)dlsym(handle, method);

    if ((FactoryGetter == nullptr)) {
      dlclose(handle);
      throw std::runtime_error("dlsym failed, error: " + std::string(dlerror()));
    }

    // Get version 1.0 of the Codec2 Store Factory.
    QC2ComponentStoreFactory* sfactory = (*FactoryGetter) (1, 0);
    if (sfactory == nullptr) {
      dlclose(handle);
      throw std::runtime_error("Unable to fetch Codec2 Store Factory!");
    }

    auto factory = std::shared_ptr<QC2ComponentStoreFactory>(sfactory,
        [handle](QC2ComponentStoreFactory* factory) {
          delete factory;
          dlclose(handle);
        }
    );
    if (is_audio) {
      factory_audio_ = factory;
    } else {
      factory_video_ = factory;
    }
  }

  // Fetch an instance of the Codec2 store, and its parameter reflector, which
  // describes the parameters of the components created from that store.
  std::shared_ptr<C2ComponentStore> store =
      is_audio ? factory_audio_->getInstance() : factory_video_->getInstance();
  if (!store) {
    throw std::runtime_error("Unable to get Codec2 Store!");
  }

  std::shared_ptr<C2ParamReflector> reflector = store->getParamReflector();
  if (!reflector) {
    throw std::runtime_error("Unable to get Codec2 Parameter Reflector!");
  }

  // Create Codec2 component with the given name.
  std::shared_ptr<C2Component> component;
  auto status = store->createComponent(name, &component);

  if (status != C2_OK) {
    throw Exception("Unable to create Codec2 component '", name,
        "', error: ", status, " !");
  }

  return new C2Module(component, mode, reflector);
}
