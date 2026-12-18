//
// Created by radue on 2/28/2026.
//

#include "../../core/tokenState.h"
#include "image.h"

#include <image.h>
#include <scheduler.h>

#include <magic_enum/magic_enum.hpp>

#include "buffer.h"
#include "context.h"
#include "device.h"
#include "vulkanContext.h"
#include "vk_enum_conversions.h"

namespace kor::vk
{

    bool Image::isFormatSupported(const kor::Image::Format format, const Flags<kor::Image::Usage> usage)
    {
        ::vk::FormatFeatureFlags required {};
        if (usage & kor::Image::Usage::eSampled)        required |= ::vk::FormatFeatureFlagBits::eSampledImage;
        if (usage & kor::Image::Usage::eStorage)        required |= ::vk::FormatFeatureFlagBits::eStorageImage;
        if (usage & kor::Image::Usage::eColorAttachment)required |= ::vk::FormatFeatureFlagBits::eColorAttachment;
        if (usage & kor::Image::Usage::eDepthStencilAttachment)
            required |= ::vk::FormatFeatureFlagBits::eDepthStencilAttachment;
        // Transfer usages constrain nothing worth asking about: every format a device has at all can
        // be copied to and from.

        // A format the conversion table has no entry for is one this engine cannot make an image of,
        // whatever the device thinks — answer for what the engine can actually do.
        ::vk::Format vkFormat;
        try {
            vkFormat = getVkFormat(format);
        } catch (const std::exception&) {
            return false;
        }

        const auto properties = Context::Runtime().getPhysicalDevice()->getFormatProperties(vkFormat);
        // Optimal tiling: what every image the engine creates uses.
        return (properties.optimalTilingFeatures & required) == required;
    }

    // Six square layers are a cube, and any six of more — a cube for each of several lights — are one too: an image that
    // could be viewed as one is made so that it can be, as a cube or an array of them. Vulkan allows it of 2D images alone,
    // square, of one sample.
    static ::vk::ImageCreateFlags CubeFlags(const kor::Image::Type type, const kor::UVec3& extent, const kor::u32 layers, const kor::SampleCount samples)
    {
        const bool cube = type == kor::Image::Type::e2D && layers >= 6 && extent.x == extent.y && samples == kor::SampleCount::e1;
        return cube ? ::vk::ImageCreateFlagBits::eCubeCompatible : ::vk::ImageCreateFlags();
    }

    Image::Image(const Builder &builder) : kor::Image(builder), _vkFormat(getVkFormat(_format)) {
        auto imageCreateFlags = ::vk::ImageCreateFlags();
        // if (_type == Type::e3D) imageCreateFlags |= ::vk::ImageCreateFlagBits::e2DArrayCompatibleKHR;
        imageCreateFlags |= CubeFlags(_type, _extent, _arrayLayers, _sampleCount);

        const auto type = getVkImageType(this->_type);
        const auto format = _vkFormat;
        const auto usage = getVkUsage(this->_usage);

        auto tiling = ::vk::ImageTiling::eOptimal;
        try {
             (void)Context::Runtime().getPhysicalDevice()->getImageFormatProperties(format, type, ::vk::ImageTiling::eOptimal, usage, imageCreateFlags);
        } catch (const std::runtime_error& err) {
            try {
                tiling = ::vk::ImageTiling::eLinear;
                (void)Context::Runtime().getPhysicalDevice()->getImageFormatProperties(format, type, ::vk::ImageTiling::eLinear, usage, imageCreateFlags);
            } catch (const std::runtime_error& err) {
                throw std::runtime_error("The specified image format is not supported by the physical device!");
            }
        }

        auto imageCreateInfo = ::vk::ImageCreateInfo()
            .setImageType(type)
            .setFormat(format)
            .setExtent(::vk::Extent3D(_extent.x, _extent.y, _extent.z))
            .setMipLevels(_mipLevels)
            .setArrayLayers(_arrayLayers)
            .setSamples(getVkSampleCount(_sampleCount))
            .setTiling(tiling)
            .setUsage(usage)
            .setSharingMode(::vk::SharingMode::eExclusive)
            .setInitialLayout(::vk::ImageLayout::eUndefined)
            .setFlags(imageCreateFlags);
        // Used from both queues, and those are two families: concurrent, so neither needs the image
        // handed over. Only then — concurrent images lose compression on some GPUs.
        const auto families = _sharedAcrossQueues ? Context::Device().sharedFamilies() : std::vector<kor::u32>{};
        if (!families.empty()) {
            imageCreateInfo.setSharingMode(::vk::SharingMode::eConcurrent).setQueueFamilyIndices(families);
        }

        const auto frameCount = _isPerFrame ? kor::Context::Scheduler().ImageCount() : 1;
        for (uint32_t i = 0; i < frameCount; i++)
        {
            auto [image, allocation] = Context::Allocator().AllocateImage(imageCreateInfo, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
            _images.push_back(image);
            _allocations.emplace_back(allocation);
            for (uint32_t mipLevel = 0; mipLevel < _mipLevels; mipLevel++) {
                for (uint32_t arrayLayer = 0; arrayLayer < _arrayLayers; arrayLayer++) {
                    kor::u32 key = (i << 24) | (mipLevel << 12) | arrayLayer;
                    _layouts[key] = ::vk::ImageLayout::eUndefined;
                    _accessMasks[key] = ::vk::AccessFlagBits::eNone;
                }
            }
        }
    }

    Image::~Image() {
        // Swap-chain images have no allocations: the swap chain owns them.
        if (_allocations.empty()) return;
        Context::DestroyWhenUnused([images = _images, allocations = _allocations] {
            for (std::size_t i = 0; i < images.size(); ++i)
                if (images[i]) Context::Allocator().FreeImage(images[i], allocations[i]);
        });
    }

    Image::Image(const std::vector<::vk::Image>& surfaceImages, const kor::UVec2 extent, const kor::Window::Format format, const SampleCount msaa,
                 std::function<kor::u32()> acquired)
        : kor::Image(Builder()
            .SetIsPerFrame(true)
            .SetType(Type::e2D)
            .SetExtent(extent)
            .SetUsage(Usage::eTransferDst | Usage::eTransferSrc | Usage::eColorAttachment)
            .SetArrayLayers(1)
            .SetMipLevels(1)
            .SetFormat(imageFormatOf(format))
            .SetSampleCount(msaa)), _vkFormat(getVkFormat(format)) {
        _bgrOrder = isBgrOrder(format);
        _images = surfaceImages;
        _copySelector = std::move(acquired);

        int frameIndex = 0;
        for (const auto& _ : surfaceImages) {
            kor::u32 key = (frameIndex << 24) | (0 << 12) | 0;
            _layouts[key] = ::vk::ImageLayout::eUndefined;
            _accessMasks[key] = ::vk::AccessFlagBits::eNone;
            frameIndex++;
        }
    }

    ::vk::ImageLayout Image::getImageLayout(const kor::u32 mipLevel, const kor::u32 arrayLayer) const
    {
        const auto currentFrame = CopyIndex();
        const auto key = (currentFrame << 24) | (mipLevel << 12) | arrayLayer;
        return _layouts[key];
    }

    ::vk::AccessFlags Image::getAccessMask(const kor::u32 mipLevel, const kor::u32 arrayLayer) const {
        const auto currentFrame = CopyIndex();
        const auto key = (currentFrame << 24) | (mipLevel << 12) | arrayLayer;
        return _accessMasks[key];
    }

    void Image::SetImageLayout(const ::vk::ImageLayout newLayout, const kor::u32 mipLevel, const kor::u32 arrayLayer) const {
        const auto currentFrame = CopyIndex();
        if (const uint32_t key = (currentFrame << 24) | (mipLevel << 12) | arrayLayer; _layouts[key] != newLayout) {
            _layouts[key] = newLayout;
        }
    }

    void Image::SetAccessMask(const ::vk::AccessFlags newAccessMask, const kor::u32 mipLevel, const kor::u32 arrayLayer) const {
        const auto currentFrame = CopyIndex();
        if (const auto key = (currentFrame << 24) | (mipLevel << 12) | arrayLayer; _accessMasks[key] != newAccessMask) {
            _accessMasks[key] = newAccessMask;
        }
    }

    ::vk::ImageAspectFlags Image::getAspectFlags() const {
        ::vk::ImageAspectFlags aspectMask = {};
        if (_usage & Usage::eDepthStencilAttachment) {
            aspectMask = ::vk::ImageAspectFlagBits::eDepth;
            if (IsStencilFormat(_format)) {
                aspectMask |= ::vk::ImageAspectFlagBits::eStencil;
            }
        } else {
            aspectMask = ::vk::ImageAspectFlagBits::eColor;
        }
        return aspectMask;
    }

    ::vk::Image Image::operator*() const
    {
        const auto currentFrame = CopyIndex();
        return _images[currentFrame];
    }

    VmaAllocation Image::getAllocation() const
    {
        const auto currentFrame = CopyIndex();
        return _allocations[currentFrame];
    }

    void Image::Clear(const kor::vk::CommandBuffer& commandBuffer, const ::vk::ClearValue& clearValue) const {
        const auto _layout = getImageLayout();
        const auto _handle = **this;

        ::vk::ImageAspectFlags aspectMask = ::vk::ImageAspectFlagBits::eColor;
        if (IsDepthStencilFormat(_format)) {
            aspectMask = ::vk::ImageAspectFlagBits::eDepth;
            if (IsStencilFormat(_format)) {
                aspectMask |= ::vk::ImageAspectFlagBits::eStencil;
            }
        }

        const auto range = ::vk::ImageSubresourceRange()
            .setAspectMask(aspectMask)
            .setBaseMipLevel(0)
            .setLevelCount(_mipLevels)
            .setBaseArrayLayer(0)
            .setLayerCount(_arrayLayers);

        if (aspectMask & ::vk::ImageAspectFlagBits::eDepth) {
            commandBuffer->clearDepthStencilImage(
                _handle,
                _layout,
                clearValue.depthStencil,
                range);
            return;
        }
        commandBuffer->clearColorImage(
            _handle,
            _layout,
            clearValue.color,
            range);
    }

    void Image::Clear(const ::vk::ClearValue& clearValue) const {
        // Not waited for: what uses the image on the GPU waits for the clear there.
        kor::detail::noteUpload(Context::Device().runSingleTimeCommand([this, clearValue](const kor::vk::CommandBuffer& commandBuffer) {
            Clear(commandBuffer, clearValue);
        }, ::vk::QueueFlagBits::eGraphics));
    }

    void Image::DoResize(const kor::UVec3 &extent) {
        // The frames still in flight may be reading the old images — a resize is not always between
        // frames: Scene::Update runs inside the frame's recording, and a window being dragged resizes
        // there, every frame. So the old ones are freed once the GPU is done with them, instead of
        // stalling the device here as this used to.
        //
        // Every copy, not only the one this frame is on. A per-frame image has one per frame in
        // flight, and resizing just the current one leaves the others at the old size — which shows up
        // a frame or two later as a copy or a render pass whose extents disagree.
        Context::DestroyWhenUnused([images = _images, allocations = _allocations] {
            for (std::size_t i = 0; i < images.size(); ++i)
                if (images[i]) Context::Allocator().FreeImage(images[i], allocations[i]);
        });

        auto imageCreateInfo = ::vk::ImageCreateInfo()
            .setImageType(getVkImageType(_type))
            .setFormat(_vkFormat)
            .setExtent(::vk::Extent3D(extent.x, extent.y, extent.z))
            .setMipLevels(_mipLevels)
            .setArrayLayers(_arrayLayers)
            .setSamples(getVkSampleCount(_sampleCount))
            .setTiling(::vk::ImageTiling::eOptimal)
            .setUsage(getVkUsage(_usage))
            .setSharingMode(::vk::SharingMode::eExclusive)
            .setInitialLayout(::vk::ImageLayout::eUndefined)
            .setFlags(CubeFlags(_type, extent, _arrayLayers, _sampleCount));
        const auto resizeFamilies = _sharedAcrossQueues ? Context::Device().sharedFamilies() : std::vector<kor::u32>{};
        if (!resizeFamilies.empty()) {
            imageCreateInfo.setSharingMode(::vk::SharingMode::eConcurrent).setQueueFamilyIndices(resizeFamilies);
        }

        for (kor::u32 frameIndex = 0; frameIndex < static_cast<kor::u32>(_images.size()); ++frameIndex) {
            auto [image, allocation] = Context::Allocator().AllocateImage(imageCreateInfo, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
            _images[frameIndex] = image;
            _allocations[frameIndex] = allocation;

            // A fresh allocation starts in eUndefined with nothing to wait on, whatever the old one
            // had been transitioned to.
            for (uint32_t mipLevel = 0; mipLevel < _mipLevels; mipLevel++) {
                for (uint32_t arrayLayer = 0; arrayLayer < _arrayLayers; arrayLayer++) {
                    kor::u32 key = (frameIndex << 24) | (mipLevel << 12) | arrayLayer;
                    _layouts[key] = ::vk::ImageLayout::eUndefined;
                    _accessMasks[key] = ::vk::AccessFlagBits::eNone;
                }
            }
        }
    }
}
