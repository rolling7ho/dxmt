/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once
#include "airconv_public.h"
#include "dxmt_pipeline_stats.hpp"
#include "dxmt_shader_cache.hpp"
#include "sha1/sha1_util.hpp"
#include "util_env.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace dxmt {

/* Writes a shader that failed to compile, and the root signature it was compiled
 * against, to DXMT_SHADER_DUMP_PATH (a Windows path, e.g. Z:\tmp\dumps) so the
 * airconv CLI can reproduce the failure offline. With DXMT_SHADER_DUMP_ALL=1,
 * DumpShader writes every shader the same way. */
inline void
DumpFailedShader(const char *stage, const void *bytecode, size_t length, const void *rootsig, size_t rootsig_length) {
  static const std::string dir = env::getEnvVar("DXMT_SHADER_DUMP_PATH");
  if (dir.empty() || !bytecode)
    return;
  uint64_t hash = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < length; i++)
    hash = (hash ^ static_cast<const uint8_t *>(bytecode)[i]) * 0x100000001b3ull;
  char name[64];
  auto write = [&](const char *suffix, const void *data, size_t size) {
    snprintf(name, sizeof(name), "\\%016llx.%s", (unsigned long long)hash, suffix);
    if (FILE *f = fopen((dir + name).c_str(), "wb")) {
      fwrite(data, 1, size, f);
      fclose(f);
    }
  };
  write(stage, bytecode, length);
  if (rootsig && rootsig != bytecode)
    write("rootsig", rootsig, rootsig_length);
}

/* Maps a raw Metal pixel format value (ORIGINAL_FORMAT) to the 4-state
 * RegisterComponentType equivalence class inspected by airconv
 * (dxbc_converter.cpp:component_type_from_pixel_format). */
inline uint8_t
CanonicalPixelFormatComponentType(uint32_t mtl_pixel_format) {
  // Matches air::MTLPixelFormat values from MTLPixelFormat.
  switch (mtl_pixel_format) {
  // Sint -> 2
  case 14:  // R8Sint
  case 24:  // R16Sint
  case 34:  // RG8Sint
  case 54:  // R32Sint
  case 64:  // RG16Sint
  case 74:  // RGBA8Sint
  case 104: // RG32Sint
  case 114: // RGBA16Sint
  case 124: // RGBA32Sint
    return 2;
  // Uint -> 3
  case 13:  // R8Uint
  case 23:  // R16Uint
  case 33:  // RG8Uint
  case 53:  // R32Uint
  case 63:  // RG16Uint
  case 73:  // RGBA8Uint
  case 91:  // RGB10A2Uint
  case 103: // RG32Uint
  case 113: // RGBA16Uint
  case 123: // RGBA32Uint
    return 3;
  // Float / Unorm / Snorm -> 1
  case 1:   // A8Unorm
  case 10:  // R8Unorm
  case 11:  // R8Unorm_sRGB
  case 12:  // R8Snorm
  case 20:  // R16Unorm
  case 22:  // R16Snorm
  case 25:  // R16Float
  case 30:  // RG8Unorm
  case 31:  // RG8Unorm_sRGB
  case 32:  // RG8Snorm
  case 40:  // B5G6R5Unorm
  case 41:  // A1BGR5Unorm
  case 42:  // ABGR4Unorm
  case 43:  // BGR5A1Unorm
  case 55:  // R32Float
  case 60:  // RG16Unorm
  case 62:  // RG16Snorm
  case 65:  // RG16Float
  case 70:  // RGBA8Unorm
  case 71:  // RGBA8Unorm_sRGB
  case 72:  // RGBA8Snorm
  case 80:  // BGRA8Unorm
  case 81:  // BGRA8Unorm_sRGB
  case 90:  // RGB10A2Unorm
  case 92:  // RG11B10Float
  case 93:  // RGB9E5Float
  case 94:  // BGR10A2Unorm
  case 554: // BGR10_XR
  case 555: // BGR10_XR_sRGB
  case 105: // RG32Float
  case 110: // RGBA16Unorm
  case 112: // RGBA16Snorm
  case 115: // RGBA16Float
  case 552: // BGRA10_XR
  case 553: // BGRA10_XR_sRGB
  case 125: // RGBA32Float
  case 130: // BC1_RGBA
  case 131: // BC1_RGBA_sRGB
  case 132: // BC2_RGBA
  case 133: // BC2_RGBA_sRGB
  case 134: // BC3_RGBA
  case 135: // BC3_RGBA_sRGB
  case 140: // BC4_RUnorm
  case 141: // BC4_RSnorm
  case 142: // BC5_RGUnorm
  case 143: // BC5_RGSnorm
  case 150: // BC6H_RGBFloat
  case 151: // BC6H_RGBUfloat
  case 152: // BC7_RGBAUnorm
  case 153: // BC7_RGBAUnorm_sRGB
    return 1;
  default:
    return 0;
  }
}

/* Shader cache: airconv's output for a shader, keyed by its bytecode and every compilation
 * argument that affects the result, so later runs skip the conversion. */
inline bool
HashCompileArguments(Sha1HashState &h, const void *pArgs, const char *stage_tag) {
  // bump when the converter's output or canonical key format changes
  h.update("gmac-d3d12-2", 12);
  h.update(stage_tag, strlen(stage_tag));
  for (auto arg = (const SM50_SHADER_COMPILATION_ARGUMENT_DATA *)pArgs; arg;
       arg = (const SM50_SHADER_COMPILATION_ARGUMENT_DATA *)arg->next) {
    h.update(arg->type);
    switch (arg->type) {
    case SM50_SHADER_COMMON: {
      auto data = (const SM50_SHADER_COMMON_DATA *)arg;
      h.update(data->metal_version);
      h.update(data->flags);
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      auto data = (const SM50_SHADER_PSO_PIXEL_SHADER_DATA *)arg;
      h.update(data->sample_mask);
      h.update(data->dual_source_blending);
      h.update(data->disable_depth_output);
      h.update(data->unorm_output_reg_mask);
      uint8_t canonical_formats[8];
      for (unsigned i = 0; i < 8; i++)
        canonical_formats[i] = CanonicalPixelFormatComponentType(data->pixel_formats[i]);
      h.update(canonical_formats);
      break;
    }
    case SM50_SHADER_IA_INPUT_LAYOUT: {
      auto data = (const SM50_SHADER_IA_INPUT_LAYOUT_DATA *)arg;
      h.update(data->index_buffer_format);
      h.update(data->slot_mask);
      h.update(data->num_elements);
      for (unsigned i = 0; i < data->num_elements; i++) {
        auto &element = data->elements[i];
        uint32_t fields[] = {element.reg, element.slot, element.aligned_byte_offset, element.format,
                             element.step_function, element.step_rate};
        h.update(fields);
      }
      break;
    }
    case SM50_SHADER_ROOT_SIGNATURE: {
      auto data = (const SM50_SHADER_ROOT_SIGNATURE_DATA *)arg;
      h.update(data->bytecode_length);
      h.update(data->bytecode, data->bytecode_length);
      break;
    }
    default:
      return false;
    }
  }
  return true;
}

inline ShaderCache &
D3D12ShaderCache() {
  return ShaderCache::getInstance(WMTMetal310);
}

inline std::string
MakeD3D12FunctionName(const char *stage_prefix, const Sha1Digest &bytecode_sha1, const Sha1Digest &args_sha1) {
  return std::string(stage_prefix) + "_" + bytecode_sha1.string().substr(0, 8) + "_" +
         args_sha1.string().substr(0, 8);
}

inline WMT::Reference<WMT::DispatchData>
LoadCachedShaderByDigest(const Sha1Digest &bytecode_sha1, const Sha1Digest &args_sha1) {
  auto key = std::make_pair(bytecode_sha1, args_sha1);
  auto result = D3D12ShaderCache().get(key);
  if (result)
    PipelineStats::getInstance().recordShaderCacheHit();
  else
    PipelineStats::getInstance().recordShaderCacheMiss();
  return result;
}

inline void
StoreCachedShaderByDigest(const Sha1Digest &bytecode_sha1, const Sha1Digest &args_sha1, WMT::DispatchData data) {
  auto key = std::make_pair(bytecode_sha1, args_sha1);
  D3D12ShaderCache().set(key, data);
}

struct CachedReflectionBlob {
  uint32_t magic;
  uint32_t version;
  MTL_SHADER_REFLECTION reflection;
};

constexpr uint32_t kCachedReflectionMagic = 0x52464C31u; // 'RFL1'
constexpr uint32_t kCachedReflectionVersion = 1u;

inline Sha1Digest
ReflectionTagDigest() {
  static const Sha1Digest tag = Sha1HashState::compute("gmac-d3d12-refl-1", 17);
  return tag;
}

/* DXMT_SKIP_SHADERS is a comma-separated list of shader hashes (as named by the
 * dumps); pipelines using one of them don't draw or dispatch. A debugging aid for
 * bisecting which pass renders wrongly. */
inline bool
IsShaderSkipped(const void *bytecode, size_t length) {
  static const std::string list = env::getEnvVar("DXMT_SKIP_SHADERS");
  if (list.empty() || !bytecode)
    return false;
  uint64_t hash = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < length; i++)
    hash = (hash ^ static_cast<const uint8_t *>(bytecode)[i]) * 0x100000001b3ull;
  char name[17];
  snprintf(name, sizeof(name), "%016llx", (unsigned long long)hash);
  return list.find(name) != std::string::npos;
}

inline uint64_t
ShaderHash(const void *bytecode, size_t length) {
  uint64_t hash = 0xcbf29ce484222325ull;
  for (size_t i = 0; bytecode && i < length; i++)
    hash = (hash ^ static_cast<const uint8_t *>(bytecode)[i]) * 0x100000001b3ull;
  return hash;
}

inline void
DumpShader(const char *stage, const void *bytecode, size_t length, const void *rootsig, size_t rootsig_length) {
  static const bool all = env::getEnvVar("DXMT_SHADER_DUMP_ALL") == "1";
  if (all)
    DumpFailedShader(stage, bytecode, length, rootsig, rootsig_length);
}

class SM50Shader {
  sm50_shader_t sm50_shader_{};

public:
  sm50_shader_t *
  operator&() {
    return &sm50_shader_;
  }

  operator sm50_shader_t() {
    return sm50_shader_;
  }

  explicit operator bool() const {
    return static_cast<bool>(sm50_shader_);
  }

  ~SM50Shader() {
    if (sm50_shader_)
      SM50Destroy(sm50_shader_);
  }
};

class SM50ShaderBitcode {
  sm50_bitcode_t sm50_bitcode_{};

public:
  sm50_bitcode_t *
  operator&() {
    return &sm50_bitcode_;
  }

  operator sm50_bitcode_t() {
    return sm50_bitcode_;
  }

  ~SM50ShaderBitcode() {
    if (sm50_bitcode_)
      SM50DestroyBitcode(sm50_bitcode_);
  }
};

class SM50Error {
  sm50_error_t sm50_error_{};

public:
  sm50_error_t *
  operator&() {
    return &sm50_error_;
  }

  operator sm50_error_t() {
    return sm50_error_;
  }

  ~SM50Error() {
    if (sm50_error_)
      SM50FreeError(sm50_error_);
  }
};

} // namespace dxmt
