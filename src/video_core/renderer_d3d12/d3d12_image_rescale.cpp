// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_d3d12/d3d12_texture_cache_internal.h"

#include <algorithm>
#include <utility>

#include "common/logging.h"
#include "common/settings.h"
#include "video_core/renderer_d3d12/d3d12_blit_image.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/surface.h"

// Resolution scaling of render targets (Settings::values.resolution_info), the D3D12 side of
// VideoCommon::TextureCache's ScaleUp/ScaleDown. See docs/xbox/xbox_resolution_scaling.md.
//
// An image keeps two resources: the guest-sized one and one at the scaled size. `resource` is
// always the current one, so views, framebuffers, barriers and everything else that names the
// image follow it without knowing about scaling. The other one waits in alt_resource.

namespace D3D12 {

using namespace TextureDetail;
using VideoCore::Surface::GetFormatType;
using VideoCore::Surface::IsPixelFormatInteger;
using VideoCore::Surface::IsPixelFormatSignedInteger;
using VideoCore::Surface::SurfaceType;

namespace {

u32 Scaled(u32 value, bool to_scaled) {
    const auto& resolution = Settings::values.resolution_info;
    return std::max(1U, to_scaled ? resolution.ScaleUp(value) : value);
}

} // Anonymous namespace

bool Image::ScaleUp(bool ignore) {
    if (!Settings::values.resolution_info.active || !runtime || !resource) {
        return false;
    }
    if (IsRescaled()) {
        return false;
    }
    return SwapScaled(true, ignore);
}

bool Image::ScaleDown(bool ignore) {
    if (!Settings::values.resolution_info.active || !runtime || !resource) {
        return false;
    }
    if (!IsRescaled()) {
        return false;
    }
    return SwapScaled(false, ignore);
}

void Image::DropDerivedCopies() {
    if (ReinterpretedAhead()) {
        // A reinterpreted copy holds newer contents than the resource: put them back first.
        WriteBackReinterpreted();
    }
    if (slice_array) {
        runtime->scheduler.DeferRelease(std::move(slice_array));
    }
    if (volume) {
        runtime->scheduler.DeferRelease(std::move(volume));
    }
    if (cube) {
        runtime->scheduler.DeferRelease(std::move(cube));
    }
    for (size_t index = 0; index < reinterpreted_sync.Count(); ++index) {
        if (reinterpreted[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted[index]));
        }
        if (reinterpreted_snapshots[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted_snapshots[index]));
        }
    }
    reinterpreted_sync = {};
    reinterpreted_families = {};
    depth_feedback.reset();
    depth_feedback_failed = false;
    depth_feedback_stale = ~u64{};
    slice_array_state = D3D12_RESOURCE_STATE_COMMON;
    volume_state = D3D12_RESOURCE_STATE_COMMON;
    cube_state = D3D12_RESOURCE_STATE_COMMON;
}

bool Image::SwapScaled(bool to_scaled, bool ignore, bool drop_derived) {
    if (to_scaled && !alt_resource) {
        // First ScaleUp: a committed resource like the guest-sized one at the scaled size. It
        // never goes through the placed heaps, so relocation and the texture budget leave it be.
        D3D12_RESOURCE_DESC desc = resource->GetDesc();
        desc.Alignment = 0;
        desc.Width = Scaled(static_cast<u32>(desc.Width), true);
        desc.Height = Scaled(desc.Height, true);
        const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(runtime->device.Get()->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&alt_resource)))) {
            if (!logged_scale_failure) {
                LOG_WARNING(Render, "D3D12: no memory for the scaled copy of {} {}x{}; it stays "
                                    "at its own size",
                            info.format, info.size.width, info.size.height);
                logged_scale_failure = true;
            }
            alt_resource.Reset();
            return false;
        }
        alt_state = D3D12_RESOURCE_STATE_COMMON;
        ignore = false;
    }
    // Pending writes to the current resource first: a placed target's first use, a reinterpreted
    // copy that is ahead. Transition does both.
    Transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (drop_derived) {
        DropDerivedCopies();
    } else if (ReinterpretedAhead()) {
        WriteBackReinterpreted();
    }

    std::swap(resource, alt_resource);
    std::swap(resource_allocation, alt_allocation);
    std::swap(state, alt_state);
    uav_work = 0;
    left_uav_in_work = 0;
    // The scaled resource is committed and was never written by another resource.
    needs_placed_init = false;
    ++write_version;
    if (to_scaled) {
        flags |= VideoCommon::ImageFlagBits::Rescaled;
        has_scaled = true;
    } else {
        flags &= ~VideoCommon::ImageFlagBits::Rescaled;
    }
    if (ignore) {
        return true;
    }
    if (!BlitScaled(to_scaled)) {
        // Nothing drawn: undo, so the contents stay where they were.
        std::swap(resource, alt_resource);
        std::swap(resource_allocation, alt_allocation);
        std::swap(state, alt_state);
        ++write_version;
        if (to_scaled) {
            flags &= ~VideoCommon::ImageFlagBits::Rescaled;
        } else {
            flags |= VideoCommon::ImageFlagBits::Rescaled;
        }
        return false;
    }
    return true;
}

bool Image::BlitScaled(bool to_scaled) {
    BlitImageHelper* const blit = runtime->blit_helper;
    if (!blit || !blit->IsAvailable()) {
        return false;
    }
    ID3D12Device* const device = runtime->device.Get();
    ID3D12Resource* const src = alt_resource.Get();
    const auto type = GetFormatType(info.format);
    const bool is_color = type == SurfaceType::ColorTexture;
    const bool is_integer = is_color && IsPixelFormatInteger(info.format);
    const bool has_stencil = !is_color && format.stencil_srv != DXGI_FORMAT_UNKNOWN;
    const D3D12_RESOURCE_DESC src_desc = src->GetDesc();
    const D3D12_RESOURCE_DESC dst_desc = resource->GetDesc();

    auto* const commands = runtime->scheduler.CommandList();
    TransitionResource(commands, src, alt_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    alt_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Transition(is_color ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE);

    bool drew = true;
    for (u16 level = 0; level < dst_desc.MipLevels; ++level) {
        const u32 src_width = std::max<u32>(1, static_cast<u32>(src_desc.Width) >> level);
        const u32 src_height = std::max<u32>(1, src_desc.Height >> level);
        const u32 dst_width = std::max<u32>(1, static_cast<u32>(dst_desc.Width) >> level);
        const u32 dst_height = std::max<u32>(1, dst_desc.Height >> level);
        const VideoCommon::Region2D src_region{
            .start = {0, 0},
            .end = {static_cast<s32>(src_width), static_cast<s32>(src_height)}};
        const VideoCommon::Region2D dst_region{
            .start = {0, 0},
            .end = {static_cast<s32>(dst_width), static_cast<s32>(dst_height)}};
        const VideoCommon::Extent2D src_size{src_width, src_height};

        const D3D12_CPU_DESCRIPTOR_HANDLE srv = runtime->view_descriptors.Allocate();
        const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{
            .Format = format.srv,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D = {.MostDetailedMip = level, .MipLevels = 1}};
        device->CreateShaderResourceView(src, &srv_desc, srv);

        if (is_color) {
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = runtime->rtv_descriptors.Allocate();
            const D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{
                .Format = format.view,
                .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D,
                .Texture2D = {.MipSlice = level}};
            device->CreateRenderTargetView(resource.Get(), &rtv_desc, rtv);
            const BlitImageHelper::Target target{rtv, format.view, 1};
            if (is_integer) {
                drew &= blit->BlitInteger(target, srv, IsPixelFormatSignedInteger(info.format), 1,
                                          dst_region, src_region, src_size);
            } else {
                drew &= blit->BlitColor(target, srv, blit->LinearSampler(), dst_region,
                                        src_region, src_size);
            }
            runtime->rtv_descriptors.Free(rtv);
        } else {
            const D3D12_CPU_DESCRIPTOR_HANDLE dsv = runtime->dsv_descriptors.Allocate();
            const D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc{
                .Format = format.dsv,
                .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D,
                .Flags = D3D12_DSV_FLAG_NONE,
                .Texture2D = {.MipSlice = level}};
            device->CreateDepthStencilView(resource.Get(), &dsv_desc, dsv);
            const BlitImageHelper::Target target{dsv, format.dsv, 1};
            if (has_stencil) {
                const D3D12_CPU_DESCRIPTOR_HANDLE stencil_srv = runtime->view_descriptors.Allocate();
                const D3D12_SHADER_RESOURCE_VIEW_DESC stencil_desc{
                    .Format = format.stencil_srv,
                    .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
                    // The stencil formats hold the value in G; the blit reads red.
                    .Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 1, 1, 1),
                    .Texture2DArray = {.MostDetailedMip = level,
                                       .MipLevels = 1,
                                       .FirstArraySlice = 0,
                                       .ArraySize = 1,
                                       .PlaneSlice = 1}};
                device->CreateShaderResourceView(src, &stencil_desc, stencil_srv);
                // Depth is never filtered: an average of two depths is a surface that is not there.
                drew &= blit->BlitDepthStencil(target, srv, stencil_srv, dst_region, src_region,
                                               src_size);
                runtime->view_descriptors.Free(stencil_srv);
            } else {
                drew &= blit->BlitDepth(target, srv, dst_region, src_region, src_size);
            }
            runtime->dsv_descriptors.Free(dsv);
        }
        runtime->view_descriptors.Free(srv);
    }
    if (!drew && !logged_scale_failure) {
        LOG_WARNING(Render, "D3D12: could not {} {} {}x{}; it stays at its size",
                    to_scaled ? "scale up" : "scale down", info.format, info.size.width,
                    info.size.height);
        logged_scale_failure = true;
    }
    return drew;
}

} // namespace D3D12
