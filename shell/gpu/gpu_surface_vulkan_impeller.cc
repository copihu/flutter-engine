// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/gpu/gpu_surface_vulkan_impeller.h"

#include "flow/surface_frame.h"
#include "flutter/fml/make_copyable.h"
#include "impeller/display_list/dl_dispatcher.h"
#include "impeller/renderer/backend/vulkan/surface_context_vk.h"
#include "impeller/renderer/surface.h"
#include "impeller/typographer/backends/skia/typographer_context_skia.h"

namespace flutter {

// ohos alignment requirements
static constexpr int kHorizontalClipAlignment = 32;
static constexpr int kVerticalClipAlignment = 16;

GPUSurfaceVulkanImpeller::GPUSurfaceVulkanImpeller(
    std::shared_ptr<impeller::Context> context) {
  if (!context || !context->IsValid()) {
    return;
  }

  auto aiks_context = std::make_shared<impeller::AiksContext>(
      context, impeller::TypographerContextSkia::Make());
  if (!aiks_context->IsValid()) {
    return;
  }

  impeller_context_ = std::move(context);
  aiks_context_ = std::move(aiks_context);
  is_valid_ = true;
}

// |Surface|
GPUSurfaceVulkanImpeller::~GPUSurfaceVulkanImpeller() = default;

// |Surface|
bool GPUSurfaceVulkanImpeller::IsValid() {
  return is_valid_;
}

// |Surface|
std::unique_ptr<SurfaceFrame> GPUSurfaceVulkanImpeller::AcquireFrame(
    const SkISize& size) {
  if (!IsValid()) {
    FML_LOG(ERROR) << "Vulkan surface was invalid.";
    return nullptr;
  }

  if (size.isEmpty()) {
    FML_LOG(ERROR) << "Vulkan surface was asked for an empty frame.";
    return nullptr;
  }

  auto& context_vk = impeller::SurfaceContextVK::Cast(*impeller_context_);
  std::unique_ptr<impeller::Surface> surface = context_vk.AcquireNextSurface();
  int image_key = context_vk.GetCurrentImageIndex();

  if (context_vk.GetAndResetChangedFlag()) {
    damage_.clear();
  }

  if (!surface) {
    FML_LOG(ERROR) << "No surface available.";
    return nullptr;
  }

  impeller::RenderTarget render_target = surface->GetRenderTarget();

  SurfaceFrame::EncodeCallback encode_callback = [this,
                                                  aiks_context =
                                                      aiks_context_,  //
                                                  render_target,
                                                  image_key,
                                                  delegate= delegate_
  ](SurfaceFrame& surface_frame, DlCanvas* canvas) mutable -> bool {
    if (!aiks_context) {
      return false;
    }

    auto display_list = surface_frame.BuildDisplayList();
    if (!display_list) {
      FML_LOG(ERROR) << "Could not build display list for surface frame.";
      return false;
    }

    if (delegate) {
      VulkanPresentInfo present_info = {
          .frame_damage = surface_frame.submit_info().frame_damage,
          .presentation_time = surface_frame.submit_info().presentation_time,
          .buffer_damage = surface_frame.submit_info().buffer_damage,
      };
      delegate->SetPresentInfo(present_info);
    }

    if (!disable_partial_repaint_ && image_key != -1) {
      for (auto& entry : damage_) {
        if (entry.first != image_key) {
          // Accumulate damage for other framebuffers
          if (surface_frame.submit_info().frame_damage) {
            entry.second.join(*surface_frame.submit_info().frame_damage);
          }
        }
      }
      // Reset accumulated damage for current framebuffer
      damage_[image_key] = SkIRect::MakeEmpty();
    }

    auto& context_vk = impeller::SurfaceContextVK::Cast(*impeller_context_);
    if (!disable_partial_repaint_ &&
        surface_frame.submit_info().buffer_damage.has_value()) {
      auto buffer_damage = surface_frame.submit_info().buffer_damage;
      if (buffer_damage->width() == 0 || buffer_damage->height() == 0) {
        // No damage to render. Skip rendering.
        FML_LOG(INFO) << "No damage to render, skip rendering.";
        auto render_rect = impeller::IRect::MakeXYWH(
            buffer_damage->x(), buffer_damage->y(), buffer_damage->width(),
            buffer_damage->height());
        render_target.SetRenderArea(render_rect);
        context_vk.SetRenderArea(render_rect);
        return true;
      }
      auto render_rect = impeller::IRect::MakeXYWH(
          buffer_damage->x(), buffer_damage->y(), buffer_damage->width(),
          buffer_damage->height());
      render_target.SetRenderArea(render_rect);
      context_vk.SetRenderArea(render_rect);
    } else {
      render_target.SetRenderArea(std::nullopt);
      context_vk.SetRenderArea(std::nullopt);
    }

    auto cull_rect = render_target.GetRenderTargetSize();
    SkIRect sk_cull_rect = SkIRect::MakeWH(cull_rect.width, cull_rect.height);
    return impeller::RenderToOnscreen(aiks_context->GetContentContext(),  //
                                      render_target,                      //
                                      display_list,                       //
                                      sk_cull_rect,                       //
                                      /*reset_host_buffer=*/true          //
    );
  };

  SurfaceFrame::FramebufferInfo framebuffer_info;
  if (!disable_partial_repaint_) {
    // Provide accumulated damage to rasterizer (area in current framebuffer
    // that lags behind front buffer)
    auto i = damage_.find(image_key);
    if (i != damage_.end()) {
      framebuffer_info.existing_damage = i->second;
    }
#ifdef __OHOS__
    framebuffer_info.supports_partial_repaint = true;
    // At this time, the alignment must be aligned with the DMA buffer block
    // size in ohos.
    framebuffer_info.horizontal_clip_alignment = kHorizontalClipAlignment;
    framebuffer_info.vertical_clip_alignment = kVerticalClipAlignment;
#endif
  }
  return std::make_unique<SurfaceFrame>(
      nullptr,           // surface
      framebuffer_info,  // framebuffer info
      encode_callback,   // encode callback
      fml::MakeCopyable([surface = std::move(surface)](const SurfaceFrame&) {
        return surface->Present();
      }),       // submit callback
      size,     // frame size
      nullptr,  // context result
      true      // display list fallback
  );
}

// |Surface|
SkMatrix GPUSurfaceVulkanImpeller::GetRootTransformation() const {
  // This backend does not currently support root surface transformations. Just
  // return identity.
  return {};
}

// |Surface|
GrDirectContext* GPUSurfaceVulkanImpeller::GetContext() {
  // Impeller != Skia.
  return nullptr;
}

// |Surface|
std::unique_ptr<GLContextResult>
GPUSurfaceVulkanImpeller::MakeRenderContextCurrent() {
  // This backend has no such concept.
  return std::make_unique<GLContextDefaultResult>(true);
}

// |Surface|
bool GPUSurfaceVulkanImpeller::EnableRasterCache() const {
  return false;
}

// |Surface|
std::shared_ptr<impeller::AiksContext>
GPUSurfaceVulkanImpeller::GetAiksContext() const {
  return aiks_context_;
}

// |Surface|
Surface::SurfaceDamageData GPUSurfaceVulkanImpeller::GetSurfaceDamageData()
    const {
  if (!is_valid_ || disable_partial_repaint_) {
    return {};
  }
#ifdef __OHOS__
  Surface::SurfaceDamageData surface_damage;
  auto& context_vk = impeller::SurfaceContextVK::Cast(*impeller_context_);
  surface_damage.supports_partial_repaint = true;
  surface_damage.horizontal_clip_alignment = kHorizontalClipAlignment;
  surface_damage.vertical_clip_alignment = kVerticalClipAlignment;
  if (context_vk.GetImagesCount() != static_cast<int>(damage_.size())) {
    return surface_damage;
  }
  // Iterate through damage_ and check if all dirty regions are zero.
  for (const auto& entry : damage_) {
    const SkIRect& rect = entry.second;
    if (!rect.isEmpty()) {
      return surface_damage;
    }
  }
  surface_damage.all_damage_rects_empty = true;
  return surface_damage;
#else
  return {};
#endif
}

}  // namespace flutter
