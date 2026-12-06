#include "d3d11_pipeline_cache.hpp"
#include "airconv_public.h"
#include "d3d11_device.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_pipeline.hpp"
#include "dxmt_pipeline_stats.hpp"
#include "dxmt_shader_cache.hpp"
#include "dxmt_tasks.hpp"
#include "log/log.hpp"
#include "sha1/sha1_util.hpp"
#include "util_env.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include "../d3d10/d3d10_input_layout.hpp"
#include <cstring>
#include <shared_mutex>
#include <vector>

namespace dxmt {

class MTLD3D11InputLayout final
    : public MTLD3D11DeviceChild<IMTLD3D11InputLayout> {
public:
  MTLD3D11InputLayout(MTLD3D11Device *device, ManagedInputLayout input_layout)
      : MTLD3D11DeviceChild<IMTLD3D11InputLayout>(device),
        input_layout(input_layout), d3d10(this) {}

  ~MTLD3D11InputLayout() {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11InputLayout) ||
        riid == __uuidof(IMTLD3D11InputLayout)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10InputLayout)) {
      *ppvObject = ref(&d3d10);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11InputLayout), riid)) {
      WARN("D3D311InputLayout: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  ManagedInputLayout GetManagedInputLayout() override { return input_layout; }

private:
  ManagedInputLayout input_layout;
  MTLD3D10InputLayout d3d10;
};

template <> struct task_trait<ThreadpoolWork *> {
  ThreadpoolWork *run_task(ThreadpoolWork *task) {
    return task->RunThreadpoolWork();
  }
  bool get_done(ThreadpoolWork *task) { return task->GetIsDone(); }
  void set_done(ThreadpoolWork *task) { task->SetIsDone(true); }
};

struct D3D11GraphicsManifestRecord {
  uint32_t magic;
  uint32_t version;
  Sha1Digest vs_sha1;
  Sha1Digest ps_sha1;
  Sha1Digest ia_sha1;
  D3D11_BLEND_DESC1 blend_desc;
  uint32_t num_rtvs;
  WMTPixelFormat rtv_formats[8];
  WMTPixelFormat dsv_format;
  WMTPrimitiveTopologyClass topology_class;
  uint32_t sample_mask;
  uint32_t gs_passthrough;
  uint8_t sample_count;
  uint8_t has_ia;
  uint8_t rasterization_enabled;
  uint8_t padding;
};

constexpr uint32_t kD3D11ManifestMagic = 0x44314D31u; // 'D1M1'
constexpr uint32_t kD3D11ManifestVersion = 1u;
constexpr size_t kMaxManifestRecordsPerPS = 8u;

struct D3D11GraphicsManifestBucket {
  uint32_t count;
  D3D11GraphicsManifestRecord records[kMaxManifestRecordsPerPS];
};

class PipelineCache : public MTLD3D11PipelineCacheBase {

  class CachedSM50Shader final : public Shader {
    PipelineCache *cache;
    sm50_shader_t shader = nullptr;
    Sha1Digest sha1_;
    MTL_SHADER_REFLECTION reflection_;
    MTL_SM50_SHADER_ARGUMENT *arguments_info_buffer;
    dxmt::mutex variants_mutex_;
    std::unordered_map<ShaderVariant, std::unique_ptr<CompiledShader>> variants;

  public:
    CachedSM50Shader(PipelineCache *cache, sm50_shader_t shader_transferred,
                     const Sha1Digest &hash, MTL_SHADER_REFLECTION &reflection)
        : cache(cache), shader(shader_transferred), sha1_(hash),
          reflection_(reflection) {
      if (reflection_.NumConstantBuffers + reflection_.NumArguments) {
        arguments_info_buffer = (MTL_SM50_SHADER_ARGUMENT *)malloc(
            sizeof(MTL_SM50_SHADER_ARGUMENT) *
            (reflection_.NumConstantBuffers + reflection_.NumArguments));
        SM50GetArgumentsInfo(shader, arguments_info_buffer,
                             arguments_info_buffer +
                                 reflection_.NumConstantBuffers);
      } else {
        arguments_info_buffer = nullptr;
      }
    }

    ~CachedSM50Shader() {
      if (shader) {
        SM50Destroy(shader);
        if (arguments_info_buffer)
          free(arguments_info_buffer);
        shader = nullptr;
      }
    };

    CachedSM50Shader(CachedSM50Shader &&moved) = delete;
    CachedSM50Shader(const CachedSM50Shader &copy) = delete;

    virtual sm50_shader_t handle() { return shader; };
    virtual MTL_SHADER_REFLECTION &reflection() { return reflection_; }
    virtual MTL_SM50_SHADER_ARGUMENT *constant_buffers_info() {
      return arguments_info_buffer;
    };
    virtual MTL_SM50_SHADER_ARGUMENT *arguments_info() {
      return arguments_info_buffer + reflection_.NumConstantBuffers;
    };
    virtual CompiledShader *get_shader(ShaderVariant variant, bool background = false) {
      std::lock_guard<dxmt::mutex> lock(variants_mutex_);
      auto c = variants.insert({variant, nullptr});
      if (c.second) {
        c.first->second = std::visit(
            [=, this](auto var) {
              return CreateVariantShader(cache->device, this, var);
            },
            variant);
        if (background)
          cache->scheduler_.submit_background(c.first->second.get());
        else
          cache->scheduler_.submit(c.first->second.get());
      }
      return c.first->second.get();
    }
    virtual const Sha1Digest &sha1() { return sha1_; };

#ifdef DXMT_DEBUG
    void *bytecode;
    size_t bytecode_length;

    virtual void dump() {
      std::fstream dump_out;
      dump_out.open("shader_dump_" + sha1_.string() + ".cso",
                    std::ios::out | std::ios::binary);
      if (dump_out) {
        dump_out.write((char *)bytecode, bytecode_length);
      }
      dump_out.close();
      WARN("shader dumped to ./shader_dump_" + sha1_.string() + ".cso");
    }
#else
    virtual void dump() {}
#endif

    virtual WMT::Reference<WMT::DispatchData> find_cached_variant(Sha1Digest &variant_digest) final {
      return cache->scache_.get(std::make_pair(sha1_, variant_digest));
    };
    virtual void update_cached_variant(Sha1Digest &variant_digest, WMT::DispatchData data) final {
      cache->scache_.set(std::make_pair(sha1_, variant_digest), data);
    }
  };

  class CachedInputLayout final : public InputLayout {
  private:
  public:
    CachedInputLayout(
        std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> &&attributes,
        uint32_t input_slot_mask)
        : attributes_(attributes), input_slot_mask_(input_slot_mask) {
      Sha1HashState h;
      h.update(input_slot_mask);
      h.update(attributes_.size());
      for (auto &el : attributes_) {
        h.update(el);
      }
      sha1_ = h.final();
    }

    virtual uint32_t input_slot_mask() final { return input_slot_mask_; }

    virtual uint32_t input_layout_element(
        MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **ppElements) final {
      *ppElements = attributes_.data();
      return attributes_.size();
    }

    virtual Sha1Digest &sha1() final { return sha1_; }

    std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> attributes_;
    Sha1Digest sha1_;
    uint32_t input_slot_mask_;
  };

  ShaderCache& scache_;
  ShaderCache& manifest_cache_;
  bool prewarm_enabled_ = true;

  task_scheduler<ThreadpoolWork *> scheduler_;

  MTLD3D11Device *device;
  StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState> blend_states;

  std::unordered_map<MTL_INPUT_LAYOUT_DESC, std::unique_ptr<CachedInputLayout>> input_layouts;
  std::unordered_map<Sha1Digest, CachedInputLayout *> input_layouts_by_sha1_;
  dxmt::mutex mutex_ia_;

  dxmt::mutex manifest_mutex_;
  std::unordered_map<Sha1Digest, D3D11GraphicsManifestBucket> manifest_buckets_;
  std::unordered_map<Sha1Digest, std::vector<D3D11GraphicsManifestRecord>> pending_by_vs_;
  std::unordered_map<Sha1Digest, std::vector<D3D11GraphicsManifestRecord>> pending_by_ia_;
  std::vector<Com<IMTLD3D11BlendState>> prewarm_blend_states_;

  StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>
      so_layouts;
  dxmt::mutex mutex_so_;

  std::unordered_map<Sha1Digest, std::unique_ptr<CachedSM50Shader>> shaders_;
  std::shared_mutex mutex_shares;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGraphicsPipeline>> pipelines_;
  dxmt::mutex mutex_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledGeometryPipeline>> pipelines_gs_;
  dxmt::mutex mutex_gs_;

  std::unordered_map<MTL_GRAPHICS_PIPELINE_DESC, std::unique_ptr<MTLCompiledTessellationMeshPipeline>> pipelines_ts_;
  dxmt::mutex mutex_ts_;

  std::unordered_map<ManagedShader, std::unique_ptr<MTLCompiledComputePipeline>> pipelines_cs_;
  dxmt::mutex mutex_cs_;

  CachedSM50Shader *CreateShader(const void *pBytecode,
                                 uint32_t BytecodeLength) {
    auto sha1 = Sha1HashState::compute(pBytecode, BytecodeLength);
    {
      std::shared_lock<std::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
    }
    sm50_error_t err;
    sm50_shader_t sm50;
    MTL_SHADER_REFLECTION reflection;
    if (SM50Initialize(pBytecode, BytecodeLength, &sm50, &reflection, &err)) {
      ERR("Failed to initialize shader: ", SM50GetErrorMessageString(err));
      SM50FreeError(err);
      return nullptr;
    }
    auto shader = std::make_unique<CachedSM50Shader>(this, sm50, sha1, reflection);
    {
      std::unique_lock<std::shared_mutex> lock(mutex_shares);
      auto result = shaders_.find(sha1);
      if (result != shaders_.end()) {
        return shaders_.at(sha1).get();
      }
#ifdef DXMT_DEBUG
      shader->bytecode = malloc(BytecodeLength);
      shader->bytecode_length = BytecodeLength;
      memcpy(shader->bytecode, pBytecode, BytecodeLength);
#endif
      return shaders_.emplace(sha1, std::move(shader)).first->second.get();
    }
  }

  void
  TryPrewarmManifestRecord(const D3D11GraphicsManifestRecord &rec) {
    if (!prewarm_enabled_ || rec.magic != kD3D11ManifestMagic || rec.version != kD3D11ManifestVersion)
      return;

    ManagedShader vs = nullptr;
    ManagedShader ps = nullptr;
    {
      std::shared_lock<std::shared_mutex> lock(mutex_shares);
      if (auto it = shaders_.find(rec.vs_sha1); it != shaders_.end())
        vs = it->second.get();
      if (auto it = shaders_.find(rec.ps_sha1); it != shaders_.end())
        ps = it->second.get();
    }
    if (!vs || !ps) {
      if (!vs) {
        std::lock_guard<dxmt::mutex> lock(manifest_mutex_);
        pending_by_vs_[rec.vs_sha1].push_back(rec);
      }
      return;
    }

    ManagedInputLayout ia = nullptr;
    if (rec.has_ia) {
      {
        std::lock_guard<dxmt::mutex> lock(mutex_ia_);
        if (auto it = input_layouts_by_sha1_.find(rec.ia_sha1); it != input_layouts_by_sha1_.end())
          ia = it->second;
      }
      if (!ia) {
        std::lock_guard<dxmt::mutex> mlock(manifest_mutex_);
        pending_by_ia_[rec.ia_sha1].push_back(rec);
        return;
      }
    }

    Com<IMTLD3D11BlendState> blend_state;
    if (FAILED(blend_states.CreateStateObject(&rec.blend_desc, &blend_state)))
      return;
    {
      std::lock_guard<dxmt::mutex> mlock(manifest_mutex_);
      prewarm_blend_states_.push_back(blend_state);
    }

    MTL_GRAPHICS_PIPELINE_DESC desc{};
    desc.VertexShader = vs;
    desc.PixelShader = ps;
    desc.BlendState = blend_state.ptr();
    desc.InputLayout = ia;
    desc.NumColorAttachments = rec.num_rtvs;
    for (unsigned i = 0; i < 8; i++)
      desc.ColorAttachmentFormats[i] = rec.rtv_formats[i];
    desc.DepthStencilFormat = rec.dsv_format;
    desc.TopologyClass = rec.topology_class;
    desc.RasterizationEnabled = rec.rasterization_enabled != 0;
    desc.SampleCount = rec.sample_count;
    desc.SampleMask = rec.sample_mask;
    desc.GSPassthrough = rec.gs_passthrough;

    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (pipelines_.find(desc) != pipelines_.end())
      return;
    auto [iter, inserted] = pipelines_.insert({desc, CreateGraphicsPipeline(device, &desc)});
    if (inserted) {
      scheduler_.submit_background(iter->second.get());
    }
  }

  void
  RecordGraphicsManifest(const MTL_GRAPHICS_PIPELINE_DESC *pDesc) {
    if (!prewarm_enabled_ || !pDesc || !pDesc->VertexShader || !pDesc->PixelShader || !pDesc->BlendState ||
        pDesc->SOLayout || pDesc->GeometryShader || pDesc->HullShader || pDesc->DomainShader)
      return;

    D3D11GraphicsManifestRecord rec{};
    rec.magic = kD3D11ManifestMagic;
    rec.version = kD3D11ManifestVersion;
    rec.vs_sha1 = pDesc->VertexShader->sha1();
    rec.ps_sha1 = pDesc->PixelShader->sha1();
    if (pDesc->InputLayout) {
      rec.ia_sha1 = pDesc->InputLayout->sha1();
      rec.has_ia = 1;
    }
    pDesc->BlendState->GetDesc1(&rec.blend_desc);
    rec.num_rtvs = pDesc->NumColorAttachments;
    for (unsigned i = 0; i < 8; i++)
      rec.rtv_formats[i] = pDesc->ColorAttachmentFormats[i];
    rec.dsv_format = pDesc->DepthStencilFormat;
    rec.topology_class = pDesc->TopologyClass;
    rec.sample_mask = pDesc->SampleMask;
    rec.gs_passthrough = pDesc->GSPassthrough;
    rec.sample_count = pDesc->SampleCount;
    rec.rasterization_enabled = pDesc->RasterizationEnabled ? 1 : 0;

    D3D11GraphicsManifestBucket bucket_copy{};
    bool changed = false;
    {
      std::lock_guard<dxmt::mutex> lock(manifest_mutex_);
      auto &bucket = manifest_buckets_[rec.ps_sha1];
      bool exists = false;
      for (uint32_t i = 0; i < bucket.count && i < kMaxManifestRecordsPerPS; i++) {
        if (std::memcmp(&bucket.records[i], &rec, sizeof(rec)) == 0) {
          exists = true;
          break;
        }
      }
      if (!exists && bucket.count < kMaxManifestRecordsPerPS) {
        bucket.records[bucket.count++] = rec;
        bucket_copy = bucket;
        changed = true;
      }
    }
    if (changed) {
      auto data = WMT::MakeDispatchData(&bucket_copy, sizeof(bucket_copy));
      manifest_cache_.set(rec.ps_sha1, data);
    }
  }

  virtual HRESULT AddVertexShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11VertexShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader =
        ref(new TShaderBase<ID3D11VertexShader, MTLD3D10VertexShader>(device, managed_shader));
    if (prewarm_enabled_) {
      std::vector<D3D11GraphicsManifestRecord> ready;
      {
        std::lock_guard<dxmt::mutex> lock(manifest_mutex_);
        if (auto it = pending_by_vs_.find(managed_shader->sha1()); it != pending_by_vs_.end()) {
          ready = std::move(it->second);
          pending_by_vs_.erase(it);
        }
      }
      for (const auto &rec : ready)
        TryPrewarmManifestRecord(rec);
    }
    return S_OK;
  }

  virtual HRESULT AddPixelShader(const void *pBytecode, uint32_t BytecodeLength,
                                 ID3D11PixelShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader = ref(new TShaderBase<ID3D11PixelShader, MTLD3D10PixelShader>(device, managed_shader));
    if (prewarm_enabled_) {
      // Speculatively pre-warm default pixel shader variant in background.
      managed_shader->get_shader(ShaderVariantPixel{0xffffffffu, false, false, 0}, true);

      // Load any persisted graphics PSO manifest records referencing this pixel shader.
      if (auto data = manifest_cache_.get(managed_shader->sha1())) {
        D3D11GraphicsManifestBucket bucket{};
        if (data.copyBytes(&bucket, sizeof(bucket)) == sizeof(bucket)) {
          uint32_t count = std::min<uint32_t>(bucket.count, kMaxManifestRecordsPerPS);
          {
            std::lock_guard<dxmt::mutex> lock(manifest_mutex_);
            manifest_buckets_[managed_shader->sha1()] = bucket;
          }
          for (uint32_t i = 0; i < count; i++) {
            TryPrewarmManifestRecord(bucket.records[i]);
          }
        }
      }
    }
    return S_OK;
  }

  virtual HRESULT AddHullShader(const void *pBytecode, uint32_t BytecodeLength,
                                ID3D11HullShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader = ref(new TShaderBase<ID3D11HullShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddDomainShader(const void *pBytecode,
                                  uint32_t BytecodeLength,
                                  ID3D11DomainShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader =
        ref(new TShaderBase<ID3D11DomainShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddGeometryShader(const void *pBytecode,
                                    uint32_t BytecodeLength,
                                    ID3D11GeometryShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader =
        ref(new TShaderBase<ID3D11GeometryShader, MTLD3D10GeometryShader>(device, managed_shader));
    return S_OK;
  }

  virtual HRESULT AddComputeShader(const void *pBytecode,
                                   uint32_t BytecodeLength,
                                   ID3D11ComputeShader **ppShader) override {
    auto managed_shader = CreateShader(pBytecode, BytecodeLength);
    if (!managed_shader) {
      return E_FAIL;
    }
    *ppShader =
        ref(new TShaderBase<ID3D11ComputeShader>(device, managed_shader));
    if (prewarm_enabled_) {
      std::lock_guard<dxmt::mutex> lock(mutex_cs_);
      if (pipelines_cs_.find(managed_shader) == pipelines_cs_.end()) {
        auto [iter, inserted] =
            pipelines_cs_.insert({managed_shader, CreateComputePipeline(device, managed_shader)});
        if (inserted)
          scheduler_.submit_background(iter->second.get());
      }
    }
    return S_OK;
  }

  HRESULT AddInputLayout(const void *pShaderBytecodeWithInputSignature,
                         const D3D11_INPUT_ELEMENT_DESC *pInputElementDesc,
                         UINT NumElements,
                         IMTLD3D11InputLayout **ppInputLayout) override {
    Sha1Digest layout_sha1{};
    {
      std::lock_guard<dxmt::mutex> lock(mutex_ia_);
      std::vector<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC> buffer(NumElements);
      uint32_t num_metal_ia_elements;
      HRESULT hr;
      if (FAILED(hr = ExtractMTLInputLayoutElements(
              device, pShaderBytecodeWithInputSignature, pInputElementDesc,
              NumElements, buffer.data(), &num_metal_ia_elements))) {
        return hr;
      }
      buffer.resize(num_metal_ia_elements);
      if (!input_layouts.contains(buffer)) {
        uint32_t input_slot_mask = 0;
        for (auto &element : buffer) {
          input_slot_mask |= (1 << element.Slot);
        }
        auto inserted = input_layouts.emplace(
            buffer, std::make_unique<CachedInputLayout>(std::move(buffer), input_slot_mask)
        );
        auto *layout_ptr = inserted.first->second.get();
        input_layouts_by_sha1_[layout_ptr->sha1()] = layout_ptr;
        layout_sha1 = layout_ptr->sha1();
        *ppInputLayout = ref(new MTLD3D11InputLayout(device, layout_ptr));
      } else {
        auto *layout_ptr = input_layouts.at(buffer).get();
        layout_sha1 = layout_ptr->sha1();
        *ppInputLayout = ref(new MTLD3D11InputLayout(device, layout_ptr));
      }
    }
    if (prewarm_enabled_) {
      std::vector<D3D11GraphicsManifestRecord> ready;
      {
        std::lock_guard<dxmt::mutex> lock(manifest_mutex_);
        if (auto it = pending_by_ia_.find(layout_sha1); it != pending_by_ia_.end()) {
          ready = std::move(it->second);
          pending_by_ia_.erase(it);
        }
      }
      for (const auto &rec : ready)
        TryPrewarmManifestRecord(rec);
    }
    return S_OK;
  }

  HRESULT
  AddStreamOutputLayout(const void *pShaderBytecode, UINT NumEntries,
                        const D3D11_SO_DECLARATION_ENTRY *pEntries,
                        UINT NumStrides, const UINT *pStrides,
                        UINT RasterizedStream,
                        IMTLD3D11StreamOutputLayout **ppSOLayout) override {
    std::lock_guard<dxmt::mutex> lock(mutex_so_);
    std::vector<MTL_SHADER_STREAM_OUTPUT_ELEMENT_DESC> buffer(NumEntries * 4);
    std::array<uint32_t, 4> strides = {{}};
    uint32_t num_metal_so_elements;
    if (FAILED(ExtractMTLStreamOutputElements(
            device, pShaderBytecode, NumEntries, pEntries, buffer.data(),
            &num_metal_so_elements))) {
      return E_FAIL;
    }
    buffer.resize(num_metal_so_elements);
    for (unsigned i = 0; i < NumStrides; i++) {
      strides[i] = pStrides[i];
    }
    MTL_STREAM_OUTPUT_DESC desc;
    memcpy(desc.Strides, strides.data(), sizeof(strides));
    desc.Elements = std::move(buffer);
    desc.RasterizedStream = RasterizedStream;
    return so_layouts.CreateStateObject(&desc, ppSOLayout);
  };

  HRESULT AddBlendState(const D3D11_BLEND_DESC1 *pBlendDesc,
                        IMTLD3D11BlendState **ppBlendState) override {
    return blend_states.CreateStateObject(pBlendDesc, ppBlendState);
  }

  void GetGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                           MTLCompiledGraphicsPipeline **ppPipeline) override {
    bool inserted = false;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);

      if (auto iter = pipelines_.find(*pDesc); iter != pipelines_.end()) {
        *ppPipeline = iter->second.get();
        return;
      }
      auto [iter, did_insert] = pipelines_.insert({*pDesc, CreateGraphicsPipeline(device, pDesc)});
      inserted = did_insert;
      if (!inserted) {
        D3D11_ASSERT(0 && "duplicated graphics pipeline");
      } else {
        scheduler_.submit(iter->second.get());
      }
      *ppPipeline = iter->second.get();
    }
    if (inserted) {
      RecordGraphicsManifest(pDesc);
    }
  }

  void GetGeometryPipeline(
      MTL_GRAPHICS_PIPELINE_DESC *pDesc,
      MTLCompiledGeometryPipeline **ppPipeline) override {
    std::lock_guard<dxmt::mutex> lock(mutex_gs_);

    if (auto iter = pipelines_gs_.find(*pDesc); iter != pipelines_gs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_gs_.insert({*pDesc, CreateGeometryPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated geometry pipeline");
    } else {
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

  void GetTessellationPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                   MTLCompiledTessellationMeshPipeline *
                                       *ppPipeline) override {
    std::lock_guard<dxmt::mutex> lock(mutex_ts_);

    if (auto iter = pipelines_ts_.find(*pDesc); iter != pipelines_ts_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_ts_.insert({*pDesc, CreateTessellationMeshPipeline(device, pDesc)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated tessellation pipeline");
    } else {
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

  void GetComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc,
                                  MTLCompiledComputePipeline **ppPipeline) override {
   std::lock_guard<dxmt::mutex> lock(mutex_cs_);

    if (auto iter = pipelines_cs_.find(pDesc->ComputeShader); iter != pipelines_cs_.end()) {
      *ppPipeline = iter->second.get();
      return;
    }
    auto [iter, inserted] = pipelines_cs_.insert({pDesc->ComputeShader, CreateComputePipeline(device, pDesc->ComputeShader)});
    if (!inserted) {
      D3D11_ASSERT(0 && "duplicated compute pipeline");
    } else {
      scheduler_.submit(iter->second.get());
    }
    *ppPipeline = iter->second.get();
  }

public:
  PipelineCache(MTLD3D11Device *pDevice) :
      scache_(ShaderCache::getInstance(pDevice->GetDXMTDevice().metalVersion())),
      manifest_cache_(ShaderCache::getNamedInstance(
          str::format("d3d11_pso_manifest_", (unsigned int)pDevice->GetDXMTDevice().metalVersion(), ".db"),
          kD3D11ManifestVersion
      )),
      prewarm_enabled_(env::getEnvVar("DXMT_SHADER_PREWARM") != "0"),
      device(pDevice),
      blend_states(pDevice),
      so_layouts(pDevice) {};
};

std::unique_ptr<MTLD3D11PipelineCacheBase>
InitializePipelineCache(MTLD3D11Device *device) {
  return std::make_unique<PipelineCache>(device);
}

}; // namespace dxmt