/*
 * Copyright 2013 The Flutter Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "ohos_image_generator.h"

#include <multimedia/image_framework/image/image_common.h>
#include <multimedia/image_framework/image/image_source_native.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <native_buffer/native_buffer.h>
#include <native_window/external_window.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

#include <multimedia/image_framework/image_pixel_map_napi.h>
#include "fml/logging.h"
#include "fml/platform/ohos/dynamic_library_loader.h"
#include "fml/trace_event.h"
#include "include/core/SkAlphaType.h"
#include "include/core/SkColorType.h"
#include "include/core/SkImageInfo.h"
#include "third_party/skia/include/codec/SkCodecAnimation.h"

#if IMPELLER_SUPPORTS_RENDERING
#include "flutter/impeller/renderer/backend/vulkan/capabilities_vk.h"
#include "flutter/impeller/renderer/backend/vulkan/context_vk.h"
#include "flutter/impeller/renderer/backend/vulkan/ohos/ohb_texture_source_vk.h"
#include "flutter/impeller/renderer/backend/vulkan/surface_context_vk.h"
#include "flutter/impeller/renderer/backend/vulkan/texture_vk.h"
#include "flutter/impeller/renderer/context.h"
#endif  // IMPELLER_SUPPORTS_RENDERING

std::atomic<size_t> flutter::OHOSImageGenerator::total_cached_bytes_{0};

namespace flutter {

#if IMPELLER_SUPPORTS_RENDERING

namespace {

/// @brief  Holds every native handle whose lifetime must outlive the
///         resulting `impeller::Texture`. Stored on the heap so that its
///         destruction is driven by the texture's deleter.
///
///         Destruction order matters and is enforced implicitly by the
///         shared_ptr deleter installed in `CreateImpellerTexture`:
///           1. `TextureVK` is deleted first, which destroys the
///              `OHBTextureSourceVK` and the underlying
///              `vk::UniqueDeviceMemory` / `vk::UniqueImage` /
///              `vk::UniqueImageView`. Vulkan no longer references the
///              imported `OH_NativeBuffer` after this point.
///           2. The deleter then drops the captured `holder` shared_ptr,
///              triggering `~DmaTextureContext`, which destroys the window
///              buffer and unrefs the native buffer in the right order.
///         Reordering these steps would violate the Vulkan spec for
///         `VK_OHOS_native_buffer` (memory must be freed before the
///         imported native buffer is released).
struct DmaTextureContext {
  std::shared_ptr<OHOSImageGenerator::PixelMapOHOS> pixelmap;
  OH_NativeBuffer* native_buffer = nullptr;
  OHNativeWindowBuffer* window_buffer = nullptr;

  ~DmaTextureContext() {
    if (window_buffer != nullptr) {
      OH_NativeWindow_DestroyNativeWindowBuffer(window_buffer);
      window_buffer = nullptr;
    }
    if (native_buffer != nullptr) {
      OH_NativeBuffer_Unreference(native_buffer);
      native_buffer = nullptr;
    }
  }
};

/// @brief  External texture source backed by an OHOS DMA pixelmap. The
///         decoded pixels live in a `SurfaceBuffer` that the Vulkan backend
///         imports through `VK_OHOS_native_buffer` -- no CPU-side copy is
///         performed and no extra GPU upload is needed.
class OhosExternalTextureSourceImpl final : public ExternalTextureSource {
 public:
  explicit OhosExternalTextureSourceImpl(
      std::shared_ptr<OHOSImageGenerator::PixelMapOHOS> pixelmap)
      : pixelmap_(std::move(pixelmap)) {}

  std::shared_ptr<impeller::Texture> CreateImpellerTexture(
      const std::shared_ptr<impeller::Context>& context) override {
    TRACE_EVENT0("flutter", "OhosExternalTextureSource::CreateImpellerTexture");

    if (!context || !context->IsValid() ||
        context->GetBackendType() != impeller::Context::BackendType::kVulkan) {
      return nullptr;
    }
    if (!pixelmap_ || !pixelmap_->IsValid() ||
        pixelmap_->allocator_type_ != IMAGE_ALLOCATOR_TYPE_DMA) {
      return nullptr;
    }

    // OHOS wires image decoding to the swapchain SurfaceContextVK. Flutter is
    // built without RTTI, so keep using Impeller's backend cast after the
    // Vulkan backend check above.
    FML_DCHECK(context->GetBackendType() ==
               impeller::Context::BackendType::kVulkan);
    auto& surface_context_vk = impeller::SurfaceContextVK::Cast(*context);
    auto context_vk = surface_context_vk.GetParent();
    if (!context_vk || !context_vk->GetDevice() ||
        !context_vk->GetCapabilities()) {
      return nullptr;
    }

    const auto& caps =
        impeller::CapabilitiesVK::Cast(*context_vk->GetCapabilities());
    if (!caps.HasExtension(
            impeller::RequiredOHOSDeviceExtensionVK::kOHOSNativeBuffer)) {
      // Without `VK_OHOS_native_buffer` the buffer cannot be imported. Fall
      // back silently and let the caller retry with the legacy decode path.
      return nullptr;
    }

    auto holder = std::make_shared<DmaTextureContext>();
    holder->pixelmap = pixelmap_;

    // `OH_PixelmapNative_GetNativeBuffer` automatically calls
    // `OH_NativeBuffer_Reference` on success; the matching
    // `OH_NativeBuffer_Unreference` lives in `~DmaTextureContext`.
    Image_ErrorCode err = OH_PixelmapNative_GetNativeBuffer(
        pixelmap_->pixelmap_, &holder->native_buffer);
    if (err != IMAGE_SUCCESS || holder->native_buffer == nullptr) {
      FML_DLOG(WARNING)
          << "OHOS DMA: OH_PixelmapNative_GetNativeBuffer failed (" << err
          << ")";
      return nullptr;
    }

    holder->window_buffer =
        OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer(
            holder->native_buffer);
    if (holder->window_buffer == nullptr) {
      FML_DLOG(WARNING)
          << "OHOS DMA: failed to wrap native buffer in window buffer";
      return nullptr;
    }

    auto texture_source = std::make_shared<impeller::OHBTextureSourceVK>(
        context_vk, holder->window_buffer);
    if (!texture_source->IsValid()) {
      FML_DLOG(WARNING)
          << "OHOS DMA: OHBTextureSourceVK rejected the native buffer ("
          << pixelmap_->width_ << "x" << pixelmap_->height_ << " fmt "
          << pixelmap_->pixel_format_ << ")";
      return nullptr;
    }

    // The custom deleter keeps `holder` alive for as long as the texture
    // exists; once the texture is destroyed its Vulkan resources are torn
    // down first, then `~DmaTextureContext` releases the native handles in
    // the correct order (see `DmaTextureContext` documentation).
    auto texture = std::shared_ptr<impeller::Texture>(
        new impeller::TextureVK(context_vk, std::move(texture_source)),
        [holder](impeller::Texture* texture) { delete texture; });
    std::ostringstream label;
    label << "ui.Image(OHOS DMABuf " << pixelmap_->width_ << "x"
          << pixelmap_->height_ << ")";
    texture->SetLabel(label.str());
    return texture;
  }

 private:
  std::shared_ptr<OHOSImageGenerator::PixelMapOHOS> pixelmap_;
};

}  // namespace

#endif  // IMPELLER_SUPPORTS_RENDERING

class OhosImageSourceLoader {
  using CreateFromDataWithUserBufferFunc =
      Image_ErrorCode (*)(uint8_t* data,
                          size_t datalength,
                          OH_ImageSourceNative** imageSource);
  using CreatePixelmapUsingAllocatorFunc =
      Image_ErrorCode (*)(OH_ImageSourceNative* source,
                          OH_DecodingOptions* opts,
                          IMAGE_ALLOCATOR_TYPE allocator,
                          OH_PixelmapNative** pixelmap);

 public:
  OhosImageSourceLoader(void);
  ~OhosImageSourceLoader() = default;
  static std::shared_ptr<OhosImageSourceLoader> GetInstance(void);
  Image_ErrorCode CreateFromDataWithUserBuffer(
      uint8_t* data,
      size_t datalength,
      OH_ImageSourceNative** imageSource);

  /// @brief  Returns true when the platform is new enough (API >= 15) to
  ///         expose `OH_ImageSourceNative_CreatePixelmapUsingAllocator`,
  ///         which lets us request a DMA-backed pixelmap.
  bool HasPixelmapAllocator() const {
    return loader_ && loader_->IsLoaded() &&
           createPixelmapUsingAllocatorFunc_ != nullptr;
  }

  /// @brief  Wrapper that forwards to the API-15 allocator entry point. The
  ///         caller is expected to gate the call behind `HasPixelmapAllocator`.
  Image_ErrorCode CreatePixelmapUsingAllocator(OH_ImageSourceNative* source,
                                               OH_DecodingOptions* opts,
                                               IMAGE_ALLOCATOR_TYPE allocator,
                                               OH_PixelmapNative** pixelmap);

 private:
  static constexpr char IMAGE_SOURCE_LIB_NAME[] = "libimage_source.so";
  std::unique_ptr<flutter::DynamicLibraryLoader> loader_;
  CreateFromDataWithUserBufferFunc createFromDataWithUserBufferFunc_ = nullptr;
  CreatePixelmapUsingAllocatorFunc createPixelmapUsingAllocatorFunc_ = nullptr;
};

static std::shared_ptr<OhosImageSourceLoader> OhosImageSourceLoderInstance =
    nullptr;
static std::once_flag OhosImageSourceLoderInitFlag;

std::shared_ptr<OhosImageSourceLoader> OhosImageSourceLoader::GetInstance() {
  std::call_once(OhosImageSourceLoderInitFlag, [&] {
    OhosImageSourceLoderInstance =
        std::shared_ptr<OhosImageSourceLoader>(new OhosImageSourceLoader());
  });
  return OhosImageSourceLoderInstance;
}

OhosImageSourceLoader::OhosImageSourceLoader(void)
    : loader_(std::make_unique<flutter::DynamicLibraryLoader>(
          IMAGE_SOURCE_LIB_NAME)) {
  // `OH_ImageSourceNative_CreatePixelmapUsingAllocator` and the matching
  // `IMAGE_ALLOCATOR_TYPE_DMA` enum are available since API 15 (verified
  // against the local NDK header). `LoadSymbols` may return false when the
  // device does not provide every requested symbol, but each individual
  // function pointer is also tested before use so older devices keep working
  // with the legacy allocator path.
  std::vector<flutter::SymbolInfo> symbols = {
      {"OH_ImageSourceNative_CreateFromDataWithUserBuffer",
       reinterpret_cast<void**>(&createFromDataWithUserBufferFunc_), 20},
      {"OH_ImageSourceNative_CreatePixelmapUsingAllocator",
       reinterpret_cast<void**>(&createPixelmapUsingAllocatorFunc_), 15},
  };

  loader_->LoadSymbols(symbols);
}

Image_ErrorCode OhosImageSourceLoader::CreateFromDataWithUserBuffer(
    uint8_t* data,
    size_t datalength,
    OH_ImageSourceNative** imageSource) {
  if (!loader_->IsLoaded() || createFromDataWithUserBufferFunc_ == nullptr) {
    return IMAGE_BAD_PARAMETER;
  }

  return createFromDataWithUserBufferFunc_(data, datalength, imageSource);
}

Image_ErrorCode OhosImageSourceLoader::CreatePixelmapUsingAllocator(
    OH_ImageSourceNative* source,
    OH_DecodingOptions* opts,
    IMAGE_ALLOCATOR_TYPE allocator,
    OH_PixelmapNative** pixelmap) {
  if (!loader_->IsLoaded() || createPixelmapUsingAllocatorFunc_ == nullptr) {
    return IMAGE_BAD_PARAMETER;
  }
  return createPixelmapUsingAllocatorFunc_(source, opts, allocator, pixelmap);
}

OHOSImageGenerator::OHOSImageGenerator(OH_ImageSourceNative* image_source,
                                       const sk_sp<SkData>& data)
    : image_source_(image_source), data_(data) {
  OH_ImageSource_Info* info = nullptr;
  OH_ImageSourceInfo_Create(&info);
  if (info == nullptr) {
    return;
  }
  uint32_t width = 0, height = 0;
  OH_ImageSourceNative_GetImageInfo(image_source, 0, info);
  OH_ImageSourceInfo_GetWidth(info, &width);
  OH_ImageSourceInfo_GetHeight(info, &height);
  OH_ImageSourceInfo_GetDynamicRange(info, &is_hdr_);
  OH_ImageSourceInfo_Release(info);
  origin_image_info_ = SkImageInfo::Make(width, height, kRGBA_8888_SkColorType,
                                         kPremul_SkAlphaType);

  // this is used for gif.
  OH_ImageSourceNative_GetFrameCount(image_source, &frame_count_);
  if (frame_count_ > 1) {
    int* temp_delay_time = new int[frame_count_];
    OH_ImageSourceNative_GetDelayTimeList(image_source, temp_delay_time,
                                          frame_count_);
    frame_time_duration_.reserve(frame_count_);
    frame_time_duration_.assign(temp_delay_time,
                                temp_delay_time + frame_count_);
    FML_LOG(INFO) << "Create animated image generator frame:" << frame_count_
                  << " duration:" << temp_delay_time[0];
    delete[] temp_delay_time;
  }
}

OHOSImageGenerator::~OHOSImageGenerator() {
  if (image_source_) {
    OH_ImageSourceNative_Release(image_source_);
    image_source_ = nullptr;
  }
  for (const auto& kv : cached_pixelmaps_) {
    if (kv.second) {
      size_t old_size = kv.second->width_ * kv.second->height_ * RBGA8888_BYTES;
      total_cached_bytes_.fetch_sub(old_size, std::memory_order_relaxed);
    }
  }
  cached_pixelmaps_.clear();
}

const SkImageInfo& OHOSImageGenerator::GetInfo() {
  TRACE_EVENT1("flutter", "Image", "GetInfo", to_string().c_str());
  return origin_image_info_;
}

unsigned int OHOSImageGenerator::GetFrameCount() const {
  return frame_count_;
}

unsigned int OHOSImageGenerator::GetPlayCount() const {
  return frame_count_ == 1 ? 1 : kInfinitePlayCount;
}

const ImageGenerator::FrameInfo OHOSImageGenerator::GetFrameInfo(
    unsigned int frame_index) {
  int32_t frame_duration = 0;
  if (frame_index < frame_time_duration_.size()) {
    frame_duration = frame_time_duration_[frame_index];
  }
  if (frame_duration < 0) {
    frame_duration = 0;
  }
  return {.required_frame = std::nullopt,
          .duration = (uint32_t)frame_duration,
          .disposal_method = SkCodecAnimation::DisposalMethod::kKeep};
}

SkISize OHOSImageGenerator::GetScaledDimensions(float desired_scale) {
  // OHOS's PixelMap has the ability to automatically resize, and it will always
  // return the requested size.
  return {int(GetInfo().width() * desired_scale),
          int(GetInfo().height() * desired_scale)};
}

bool OHOSImageGenerator::GetPixels(const SkImageInfo& info,
                                   void* pixels,
                                   size_t row_bytes,
                                   unsigned int frame_index,
                                   std::optional<unsigned int> prior_frame) {
  std::string trace_str = to_string() + "->" + std::to_string(info.width()) +
                          "*" + std::to_string(info.height()) +
                          "-index:" + std::to_string(frame_index);
  TRACE_EVENT1("flutter", "Image", "GetPixelsOHOS", trace_str.c_str());
  if (frame_index == 0) {
    FML_DLOG(INFO) << trace_str;
  }

  if (image_source_ == nullptr) {
    FML_LOG(ERROR) << "image_source is nullptr";
    return false;
  }

  if (info.colorType() != kRGBA_8888_SkColorType) {
    FML_LOG(ERROR) << "invailed color type:" << std::to_string(info.colorType())
                   << " " << to_string();
    return false;
  }

  std::shared_ptr<PixelMapOHOS> image_pixelmap = nullptr;
  if (cached_pixelmaps_.find(frame_index) != cached_pixelmaps_.end()) {
    // find pixelmap from the cache.
    image_pixelmap = cached_pixelmaps_[frame_index];
    if ((int)image_pixelmap->width_ != info.width() ||
        (int)image_pixelmap->height_ != info.height()) {
      // this cannot happen.
      FML_LOG(WARNING) << "get changed size:"
                       << std::to_string(image_pixelmap->width_) << "*"
                       << std::to_string(image_pixelmap->height_) << "->"
                       << std::to_string(info.width()) << "*"
                       << std::to_string(info.height());
      image_pixelmap = nullptr;
    }
  }

  if (image_pixelmap == nullptr) {
    image_pixelmap = CreatePixelMap(info.width(), info.height(), frame_index);
  }

  if (image_pixelmap) {
    uint32_t buffer_size =
        image_pixelmap->width_ * image_pixelmap->height_ * RBGA8888_BYTES;
    std::string trace_str = "size:" + std::to_string(buffer_size) +
                            "-stride:" + std::to_string(row_bytes);
    TRACE_EVENT1("flutter", "Image", "ReadPixels", trace_str.c_str());
    if (frame_index == 0) {
      FML_DLOG(INFO) << trace_str;
    }
    Image_ErrorCode err_code =
        image_pixelmap->ReadPixels((uint8_t*)pixels, buffer_size, row_bytes);
    if (err_code != IMAGE_SUCCESS) {
      FML_LOG(ERROR) << "Pixelmap ReadPixels failed:" << err_code << " "
                     << to_string();
      return false;
    }
    if (image_pixelmap && frame_count_ > 1 &&
        total_cached_bytes_ <= kMaxGlobalCacheSize - buffer_size) {
      // Cache animated images to improve performance.
      cached_pixelmaps_[frame_index] = image_pixelmap;
      total_cached_bytes_.fetch_add(buffer_size, std::memory_order_relaxed);
    }
    return true;
  } else {
    return false;
  }
}

std::unique_ptr<ExternalTextureSource>
OHOSImageGenerator::CreateExternalTextureSource(
    const SkISize& decode_dimensions,
    unsigned int frame_index,
    std::optional<unsigned int> prior_frame) {
#if IMPELLER_SUPPORTS_RENDERING
  // The fast path is only beneficial for fully decoded, single-frame still
  // images: animated frames must remain in the LRU cache for blending and
  // we have no way to feed an external texture into that pipeline.
  if (frame_count_ != 1 || prior_frame.has_value()) {
    return nullptr;
  }
  if (decode_dimensions.isEmpty()) {
    return nullptr;
  }
  if (image_source_ == nullptr) {
    return nullptr;
  }
  // Skip when the platform decoder cannot expose a DMA allocator at all, or
  // when the image must stay on the legacy CPU decode path.
  auto loader = OhosImageSourceLoader::GetInstance();
  if (!loader || !loader->HasPixelmapAllocator() || is_hdr_) {
    return nullptr;
  }
  TRACE_EVENT1("flutter", "Image", "CreateExternalTextureSourceOHOS",
               to_string().c_str());

  auto pixelmap =
      CreatePixelMap(decode_dimensions.width(), decode_dimensions.height(),
                     static_cast<int>(frame_index),
                     /*prefer_dma=*/true);
  if (!pixelmap || !pixelmap->IsValid() ||
      pixelmap->allocator_type_ != IMAGE_ALLOCATOR_TYPE_DMA) {
    return nullptr;
  }
  // The platform decoder may round the request up/down (alignment, optimal
  // sub-sampling). The downstream Flutter code treats the returned texture
  // as having `decode_dimensions`, so any mismatch would render scaled or
  // off-by-one. Fall back to the legacy CPU path in that case rather than
  // try to patch up the discrepancy here.
  if (static_cast<int>(pixelmap->width_) != decode_dimensions.width() ||
      static_cast<int>(pixelmap->height_) != decode_dimensions.height()) {
    FML_DLOG(WARNING) << "OHOS DMA: pixelmap actual size " << pixelmap->width_
                      << "x" << pixelmap->height_ << " != requested "
                      << decode_dimensions.width() << "x"
                      << decode_dimensions.height() << "; falling back";
    return nullptr;
  }
  return std::make_unique<OhosExternalTextureSourceImpl>(std::move(pixelmap));
#else
  (void)decode_dimensions;
  (void)frame_index;
  (void)prior_frame;
  return nullptr;
#endif  // IMPELLER_SUPPORTS_RENDERING
}

std::shared_ptr<ImageGenerator> OHOSImageGenerator::MakeFromData(
    sk_sp<SkData> data) {
  // Return directly if the image data is empty.
  if (!data->data() || !data->size()) {
    return nullptr;
  }
  TRACE_EVENT1("flutter", "Image", "MakeFromDataOHOS",
               std::to_string(data->size()).c_str());

  OH_ImageSourceNative* image_source = nullptr;

  bool isHeldSkData = true;
  Image_ErrorCode err_code = IMAGE_BAD_PARAMETER;
  std::shared_ptr<OhosImageSourceLoader> ohosImageSourceLoader =
      OhosImageSourceLoader::GetInstance();
  if (ohosImageSourceLoader != nullptr) {
    err_code = ohosImageSourceLoader->CreateFromDataWithUserBuffer(
        (uint8_t*)data->bytes(), data->size(), &image_source);
  }

  if (err_code != IMAGE_SUCCESS || image_source == nullptr) {
    // The data will be coyied to ImageSourceNative.
    // No modifications will be made to origin data.
    err_code = OH_ImageSourceNative_CreateFromData((uint8_t*)data->bytes(),
                                                   data->size(), &image_source);
    if (err_code != IMAGE_SUCCESS || image_source == nullptr) {
      FML_LOG(ERROR) << "Create ImageSource failed: " << err_code;
      return nullptr;
    }
    isHeldSkData = false;
  }

  // Preventing data from being released by the system
  std::shared_ptr<OHOSImageGenerator> generator(new OHOSImageGenerator(
      image_source, isHeldSkData ? data : sk_sp<SkData>()));

  if (generator->IsValidImageData()) {
    return generator;
  } else {
    FML_LOG(ERROR) << "Invalid ImageData:" << generator->to_string();
    return nullptr;
  }
}

std::shared_ptr<OHOSImageGenerator::PixelMapOHOS>
OHOSImageGenerator::CreatePixelMap(int width,
                                   int height,
                                   int frame_index,
                                   bool prefer_dma) {
  OH_DecodingOptions* opts = nullptr;
  Image_ErrorCode err_code = OH_DecodingOptions_Create(&opts);
  if (err_code != IMAGE_SUCCESS || opts == nullptr) {
    FML_LOG(ERROR) << "Create DecodingOptions failed:" << err_code;
    return nullptr;
  }

  Image_Size size = {(uint32_t)width, (uint32_t)height};
  OH_DecodingOptions_SetDesiredSize(opts, &size);
  OH_DecodingOptions_SetPixelFormat(opts, PIXEL_FORMAT_RGBA_8888);

  // NOTE(zero-copy alpha semantics): Flutter expects premultiplied alpha
  // throughout the pipeline (see `OHOSImageGenerator`'s constructor which
  // hard-codes `kPremul_SkAlphaType`). The OHOS image decoder produces
  // premultiplied output by default for these formats, but if the SDK
  // exposes `OH_DecodingOptions_SetDesiredAlphaType` in a future API level
  // we should set it explicitly here, and additionally read back
  // `OH_PixelmapImageInfo` alpha type for the DMA path -- otherwise an
  // unpremultiplied DMA buffer would render with white/grey halos because
  // the GPU path skips the CPU-side `SkBitmap` swizzle.

  // HDR requires the RGBA1010102 format and will need future support.
  OH_DecodingOptions_SetDesiredDynamicRange(opts, IMAGE_DYNAMIC_RANGE_SDR);
  OH_DecodingOptions_SetIndex(opts, frame_index);

  // NOTE(EXIF orientation): the OHOS image decoder does not auto-rotate
  // pixels based on EXIF orientation tags; both `GetPixels` (CPU path)
  // and the DMA fast path therefore return the image in its stored
  // orientation. This matches the existing OHOS CPU behaviour, but it
  // differs from Skia codecs on other platforms which apply the EXIF
  // rotation in `image_info()`. If/when OHOS exposes an orientation API
  // (e.g. `OH_ImageSourceInfo_GetOrientation`), both paths should
  // consume it consistently here.
  OH_PixelmapNative* pixelmap = nullptr;
  IMAGE_ALLOCATOR_TYPE actual_allocator = IMAGE_ALLOCATOR_TYPE_AUTO;
  // Prefer a DMA-backed pixelmap only when the caller intends to import the
  // result into Vulkan. Regular `GetPixels` callers need CPU-readable pixels
  // and should stay on the legacy allocator path. HDR decodes still go
  // through the regular allocator since the GPU import path is currently
  // SDR-only. The allocator entry point is API 15+.
  auto loader = OhosImageSourceLoader::GetInstance();
  if (prefer_dma && !is_hdr_ && loader && loader->HasPixelmapAllocator()) {
    err_code = loader->CreatePixelmapUsingAllocator(
        image_source_, opts, IMAGE_ALLOCATOR_TYPE_DMA, &pixelmap);
    if (err_code == IMAGE_SUCCESS && pixelmap != nullptr) {
      actual_allocator = IMAGE_ALLOCATOR_TYPE_DMA;
    } else {
      // Failure here is expected for formats that the DMA allocator does
      // not support (e.g. SVG). Drop the half-initialized pixelmap and
      // retry with the legacy code path -- this is not an error per se.
      FML_DLOG(WARNING) << "OHOS DMA: CreatePixelmapUsingAllocator failed ("
                        << err_code << "), falling back to legacy allocator "
                        << to_string();
      if (pixelmap) {
        OH_PixelmapNative_Release(pixelmap);
        pixelmap = nullptr;
      }
    }
  }

  if (pixelmap == nullptr) {
    err_code =
        OH_ImageSourceNative_CreatePixelmap(image_source_, opts, &pixelmap);
    // The legacy entry point picks DMA or SHARE_MEMORY internally; we have
    // no way to read back the choice, so leave `actual_allocator` as AUTO.
  }
  OH_DecodingOptions_Release(opts);

  if (pixelmap && err_code == IMAGE_SUCCESS) {
    auto image_pixelmap =
        std::make_shared<PixelMapOHOS>(pixelmap, actual_allocator);
    FML_LOG(INFO) << "Create Pixelmap size:"
                  << std::to_string(image_pixelmap->width_) << "*"
                  << std::to_string(image_pixelmap->height_) << " stride "
                  << std::to_string(image_pixelmap->row_stride_) << " format "
                  << std::to_string(image_pixelmap->pixel_format_)
                  << " allocator "
                  << std::to_string(image_pixelmap->allocator_type_);
    return image_pixelmap;
  } else {
    FML_LOG(ERROR) << "Create Pixelmap from Image source failed:" << err_code
                   << " request size:" << std::to_string(width) << "*"
                   << std::to_string(height) << " " << to_string();
    if (pixelmap) {
      OH_PixelmapNative_Release(pixelmap);
    }
    return nullptr;
  }
}

bool OHOSImageGenerator::IsValidImageData() {
  return GetInfo().width() != 0 && GetInfo().height() != 0 && frame_count_ != 0;
}

OHOSImageGenerator::PixelMapOHOS::PixelMapOHOS(
    OH_PixelmapNative* pixelmap,
    IMAGE_ALLOCATOR_TYPE allocator_type)
    : allocator_type_(allocator_type) {
  if (pixelmap == nullptr) {
    return;
  }
  pixelmap_ = pixelmap;
  OH_Pixelmap_ImageInfo* info = nullptr;
  OH_PixelmapImageInfo_Create(&info);
  if (info == nullptr) {
    return;
  }
  OH_PixelmapNative_GetImageInfo(pixelmap, info);
  OH_PixelmapImageInfo_GetWidth(info, &width_);
  OH_PixelmapImageInfo_GetHeight(info, &height_);
  OH_PixelmapImageInfo_GetRowStride(info, &row_stride_);
  OH_PixelmapImageInfo_GetPixelFormat(info, &pixel_format_);
  OH_PixelmapImageInfo_Release(info);
}

Image_ErrorCode OHOSImageGenerator::PixelMapOHOS::ReadPixels(
    uint8_t* dst_buffer,
    uint32_t buffer_size,
    uint32_t row_stride) {
  if (pixelmap_ == nullptr || row_stride < width_ * RBGA8888_BYTES) {
    return IMAGE_BAD_PARAMETER;
  }
  Image_ErrorCode ret_code = IMAGE_SUCCESS;
  uint8_t* temp_dst_buffer = dst_buffer;
  if (row_stride > width_ * RBGA8888_BYTES) {
    temp_dst_buffer = new uint8_t[buffer_size];
  }
  if (temp_dst_buffer != NULL) {
    size_t dst_size = buffer_size;
    ret_code =
        OH_PixelmapNative_ReadPixels(pixelmap_, temp_dst_buffer, &dst_size);
  }
  if (row_stride > width_ * RBGA8888_BYTES && temp_dst_buffer != nullptr) {
    if (ret_code == IMAGE_SUCCESS) {
      for (int i = 0; i < int(height_); i++) {
        memcpy(dst_buffer + row_stride * i,
               temp_dst_buffer + (width_ * RBGA8888_BYTES) * i,
               width_ * RBGA8888_BYTES);
      }
    }
    delete[] temp_dst_buffer;
  }
  return ret_code;
}

}  // namespace flutter