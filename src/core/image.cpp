//
// Created by radue on 2/18/2026.
//

#include <image.h>
#include "resourceState.h"
#include <buffer.h>
#include <commandBuffer.h>
#include <framebuffer.h>
#include <surface.h>

#include "../backends/vulkan/image.h"
#include "../../include/window.h"

#include "context.h"
#include "imageView.h"

namespace kor
{
    // The per-subresource access tracking lives here, in the core, rather than in a backend, so the
    // barrier resolver and both backends share one notion of current state. It persists between
    // command buffers because the resource's state does: what one frame leaves behind is what the
    // next starts from.
    //
    // That is sound only because a frame records and submits exactly one command buffer
    // (Scheduler::Draw), so record order is execute order. Should that become several buffers, or
    // several threads, the resolver needs per-buffer entry/exit states reconciled at submit instead
    // of a single value read at record time.
    kor::u32 Image::TrackingFrame() const { return CopyIndex(); }

    kor::u32 Image::CopyIndex() const
    {
        // Only a per-frame image has more than one copy, and only then does which frame it is matter.
        // Asked rather than remembered, so it is always the copy a command recorded now would touch.
        if (!_isPerFrame) return 0;
        if (_copySelector) return _copySelector();
        if (!Context::HasDevice() || Context::IsHeadless()) return 0;
        return Context::Scheduler().CurrentImageIndex();
    }

    std::optional<ResourceAccess> Image::TrackedAccess(const kor::u32 mipLevel, const kor::u32 arrayLayer) const
    {
        const auto tracked = _trackedAccess.find(TrackingKey(mipLevel, arrayLayer));
        if (tracked == _trackedAccess.end()) return std::nullopt;
        return tracked->second;
    }

    void Image::SetTrackedAccess(const ResourceAccess access, const kor::u32 mipLevel, const kor::u32 arrayLayer) const
    {
        _trackedAccess[TrackingKey(mipLevel, arrayLayer)] = access;
    }

    kor::Result<std::unique_ptr<Image>> Image::Builder::Create() const
    {
        BeginAttempt();

        if (auto v = Validate(); !v) return std::unexpected(v.error());

        const auto api = Context::ActiveAPI();
        if (api != API::eVulkan)
            return Fail(ErrorCode::eUnknownApi, "Unknown graphics API!");

        // What no device can make, said here: handed on, an image with no usage is an assertion in the allocator,
        // and one with no size an error from the driver that names neither.
        if (!usage)
            return Fail(ErrorCode::eInvalidArgument, "An image needs at least one usage: what it will be used as (eSampled, eStorage, "
                                                     "eColorAttachment, eDepthStencilAttachment, eTransferSrc, eTransferDst).");
        if (extent.x == 0 || extent.y == 0 || extent.z == 0)
            return Fail(ErrorCode::eInvalidArgument, "An image is at least 1 each way, and this one is {} x {} x {}.", extent.x, extent.y, extent.z);
        if ((type != Type::e3D && extent.z != 1) || (type == Type::e1D && extent.y != 1))
            return Fail(ErrorCode::eInvalidArgument, "{} and this one is {} x {} x {}.",
                        type == Type::e1D ? "A row (e1D) is 1 high and 1 deep," : "A picture (e2D) is 1 deep — a volume is e3D —", extent.x, extent.y, extent.z);
        if (arrayLayers == 0)
            return Fail(ErrorCode::eInvalidArgument, "An image has at least one layer, and this one has 0.");

        // Construct and (optionally) upload inside Guard(): any backend exception becomes a
        // kor::Error, and a staging-buffer failure is re-thrown with its own cause attached.
        return Guard(ErrorCode::eBackend, [&]() -> std::unique_ptr<Image> {
        // The object, not a Resource: Materialize() builds the owning Resource around it. The
        // upload below needs a ResourceRef, so it takes an unsafe (untracked) one — sound here
        // because the image cannot outlive this scope before we hand it over.
        std::unique_ptr<Image> image = kor::MakeBackendPtr<Image, vk::Image>(*this);

        const auto imageRef = ResourceRef<const Image>(image.get());

        // Upload initial pixel data, if any was supplied via SetData(). Uses the same
        // staging-buffer + copy path as the importer, so it works on both backends.
        if (!data.empty()) {
            const auto staging = kor::Buffer::Builder<std::byte>()
                .SetDataView(std::span<const std::byte>(data))
                .SetUsage(kor::Buffer::Usage::eTransferSrc)
                .SetType(kor::Buffer::Type::eStaging)
                .Build();

            // The staging buffer is an internal detail of the upload, so its failure is *our*
            // failure — rethrow it so Guard() turns it back into our error, with the allocation
            // failure kept as the cause the user actually needs to see.
            if (!staging.Valid()) {
                throw BackendException(CausedBy(
                    Error{ .code = ErrorCode::eBackend, .message = "Could not stage the image's initial pixel data." },
                    staging.ErrorPtr()));
            }

            // One submission, not waited for: whatever samples the image — the frame, or a one-off
            // after this — waits for it on the GPU. The staging buffer may go meanwhile; Koral
            // destroys a GPU object only once the GPU is past what was submitted before it went.
            (void)CommandBuffer::Upload([&](CommandBuffer& commandBuffer) {
                commandBuffer.CopyBufferToImage(staging, imageRef, kor::Copy {
                    .imageBaseArrayLayer = 0,
                    .imageLayerCount = image->ArrayLayers(),
                    .imageMipLevel = 0,
                });
                if (image->MipLevels() > 1) commandBuffer.GenerateMipmaps(imageRef);
                // Leave it ready for the first way it can be read by a shader: descriptors bind a
                // sampled image read-only, a storage image in the general layout. An image a shader
                // can't read at all stays where the copy left it; the read-only layout would be
                // invalid for it (VUID-VkImageMemoryBarrier-oldLayout-01211).
                const auto usage = image->UsageFlags();
                if (usage & Image::Usage::eSampled)
                    commandBuffer.Barrier({}, {{ imageRef, ResourceAccess::eAllShaderRead }});
                else if (usage & Image::Usage::eStorage)
                    commandBuffer.Barrier({}, {{ imageRef, ResourceAccess::eAllShaderReadWrite }});
            }, CommandBuffer::Usage::eGraphics);
        }

        return image;
        });
    }


    kor::Resource<Image> Image::Builder::Build(const std::source_location where) const
    {
        return Materialize<Image>(*this, "Image", where);
    }

    kor::u32 Image::ChannelSize(const kor::Image::Format format)
    {
        switch (format)
        {
        case Format::eR8_UNORM:
        case Format::eR8_SNORM:
        case Format::eR8_UINT:
        case Format::eR8_SINT:
            return 1;
        case Format::eRG8_UNORM:
        case Format::eRG8_SNORM:
        case Format::eRG8_UINT:
        case Format::eRG8_SINT:
            return 1;
        case Format::eRGB8_UNORM:
        case Format::eRGB8_SNORM:
        case Format::eRGB8_UINT:
        case Format::eRGB8_SINT:
        case Format::eRGB8_SRGB:
            return 1;
        case Format::eRGBA8_UNORM:
        case Format::eRGBA8_SNORM:
        case Format::eRGBA8_UINT:
        case Format::eRGBA8_SINT:
        case Format::eRGBA8_SRGB:
            return 1;
        case Format::eR16_UNORM:
        case Format::eR16_SNORM:
        case Format::eR16_UINT:
        case Format::eR16_SINT:
        case Format::eR16_SFLOAT:
            return 2;
        case Format::eRG16_UNORM:
        case Format::eRG16_SNORM:
        case Format::eRG16_UINT:
        case Format::eRG16_SINT:
        case Format::eRG16_SFLOAT:
            return 2;
        case Format::eRGB16_UNORM:
        case Format::eRGB16_SNORM:
        case Format::eRGB16_UINT:
        case Format::eRGB16_SINT:
        case Format::eRGB16_SFLOAT:
            return 2;
        case Format::eRGBA16_UNORM:
        case Format::eRGBA16_SNORM:
        case Format::eRGBA16_UINT:
        case Format::eRGBA16_SINT:
        case Format::eRGBA16_SFLOAT:
            return 2;
        case Format::eR32_UINT:
        case Format::eR32_SINT:
        case Format::eR32_SFLOAT:
            return 4;
        case Format::eRG32_UINT:
        case Format::eRG32_SINT:
        case Format::eRG32_SFLOAT:
            return 4;
        case Format::eRGB32_UINT:
        case Format::eRGB32_SINT:
        case Format::eRGB32_SFLOAT:
            return 4;
        case Format::eRGBA32_UINT:
        case Format::eRGBA32_SINT:
        case Format::eRGBA32_SFLOAT:
            return 4;
        case Format::eD16_UNORM:
            return 2;
        case Format::eD24_UNORM_S8_UINT:
            return 4;
        case Format::eD32_SFLOAT:
            return 4;
        case Format::eD32_SFLOAT_S8_UINT:
            return 4;
        default: throw std::runtime_error("Unsupported image format for pixel size!");
        }
    }

    kor::u32 Image::ChannelCount(const kor::Image::Format format)
    {
        switch (format)
        {
        case Format::eR8_UNORM:
        case Format::eR8_SNORM:
        case Format::eR8_UINT:
        case Format::eR8_SINT:
        case Format::eR16_UNORM:
        case Format::eR16_SNORM:
        case Format::eR16_UINT:
        case Format::eR16_SINT:
        case Format::eR16_SFLOAT:
        case Format::eR32_UINT:
        case Format::eR32_SINT:
        case Format::eR32_SFLOAT:
            return 1;
        case Format::eRG8_UNORM:
        case Format::eRG8_SNORM:
        case Format::eRG8_UINT:
        case Format::eRG8_SINT:
        case Format::eRG16_UNORM:
        case Format::eRG16_SNORM:
        case Format::eRG16_UINT:
        case Format::eRG16_SINT:
        case Format::eRG16_SFLOAT:
        case Format::eRG32_UINT:
        case Format::eRG32_SINT:
        case Format::eRG32_SFLOAT:
            return 2;
        case Format::eRGB8_UNORM:
        case Format::eRGB8_SNORM:
        case Format::eRGB8_UINT:
        case Format::eRGB8_SINT:
        case Format::eRGB8_SRGB:
        case Format::eRGB16_UNORM:
        case Format::eRGB16_SNORM:
        case Format::eRGB16_UINT:
        case Format::eRGB16_SINT:
        case Format::eRGB16_SFLOAT:
        case Format::eRGB32_UINT:
        case Format::eRGB32_SINT:
        case Format::eRGB32_SFLOAT:
            return 3;
        case Format::eRGBA8_UNORM:
        case Format::eRGBA8_SNORM:
        case Format::eRGBA8_UINT:
        case Format::eRGBA8_SINT:
        case Format::eRGBA8_SRGB:
        case Format::eRGBA16_UNORM:
        case Format::eRGBA16_SNORM:
        case Format::eRGBA16_UINT:
        case Format::eRGBA16_SINT:
        case Format::eRGBA16_SFLOAT:
        case Format::eRGBA32_UINT:
        case Format::eRGBA32_SINT:
        case Format::eRGBA32_SFLOAT:
            return 4;
        case Format::eD16_UNORM:
        case Format::eD32_SFLOAT:
            return 1;
        case Format::eD24_UNORM_S8_UINT:
        case Format::eD32_SFLOAT_S8_UINT:
            return 2;
        default: throw std::runtime_error("Unsupported image format for channel count!");
        }
    }

    void Image::Resize(const kor::UVec3& extent)
    {
        if (_extent == extent || extent.x == 0 || extent.y == 0 || extent.z == 0) return;

        // Not halfway through another thread's End(): that reads the state cleared below, and (Vulkan) the
        // image handles and layouts the backend replaces.
        std::lock_guard lock(detail::ResourceStateMutex());

        // The extent first, since a backend builds the new image from it.
        _extent = extent;
        DoResize(extent);

        // A replaced image is a *new* image: it starts in an undefined layout with nothing to wait on,
        // whatever the one before it had been transitioned to. Forgetting that here is what makes the
        // next use emit the barrier it needs — without it the resolver compares against the old
        // image's state, decides nothing is required, and the GPU reads an untransitioned image.
        _trackedAccess.clear();

        // The views handed out by View() are kept: a view rebuilds itself against the new storage
        // the next time it is used (it compares generations), so whatever holds one — a framebuffer
        // made from this image, a descriptor set — keeps working. Dropping them here once left every
        // framebuffer built from an Image holding a dead view after its first Resize.

        // Anything holding a handle to the old image — an image view above all — finds out through this.
        ++_generation;
    }

    ImageShape Image::NaturalShape() const
    {
        switch (_type) {
        case Type::e1D: return _arrayLayers > 1 ? ImageShape::e1DArray : ImageShape::e1D;
        case Type::e3D: return ImageShape::e3D;   // a volume has no array form
        // Six layers could be a cube map, and an attachment cannot tell: rendering into a cube is
        // rendering into its layers, which is what an array view gives. Only a shader's own
        // declaration settles the other reading, and a descriptor set uses that instead of this.
        default:        return _arrayLayers > 1 ? ImageShape::e2DArray : ImageShape::e2D;
        }
    }

    ResourceRef<const ImageView> Image::View(const ImageShape shape, const ViewCoverage coverage) const
    {
        const auto slot = ViewSlot(shape, coverage);
        if (slot >= _defaultViews.size()) return {};

        // A poisoned entry is kept rather than retried: the reason it failed is a disagreement
        // between this image and the shape asked for, and nothing about a second attempt would
        // change that. It carries its error, and whoever binds it inherits it.
        if (_defaultViews[slot].Valid() || _defaultViews[slot].Poisoned())
            return ResourceRef<const ImageView>(_defaultViews[slot]);

        // What the shader asked for, mapped onto how a view says it. A shape reflection could not
        // name leaves nothing to build.
        const auto type = [shape]() -> std::optional<ImageView::Type> {
            switch (shape) {
            case ImageShape::e1D:        return ImageView::Type::e1D;
            case ImageShape::e2D:        return ImageView::Type::e2D;
            case ImageShape::e3D:        return ImageView::Type::e3D;
            case ImageShape::eCube:      return ImageView::Type::eCube;
            case ImageShape::e1DArray:   return ImageView::Type::e1DArray;
            case ImageShape::e2DArray:   return ImageView::Type::e2DArray;
            case ImageShape::eCubeArray: return ImageView::Type::eCubeArray;
            default:                     return std::nullopt;
            }
        }();

        if (!type) {
            log::Error("Cannot make a default view of this image: the binding's shape is not one a "
                       "view can be built for. Build the view yourself with ImageView::Builder.");
            return {};
        }

        // Every layer either way, and every mip level only for a view that will be sampled: a
        // texture with one mip level has nothing for mip mapping to select from, while a view
        // rendered into must name exactly one. Neither is ImageView::Builder's own default, which
        // is one level of one layer — that is for saying precisely what you want, and this is for
        // not having to. @see Image::ViewCoverage
        //
        // An untracked ref to ourselves is sound here, and only here: the view is owned by this
        // image, so it cannot outlive the thing it points at. Every other route to an image takes a
        // tracked ref, because every other holder can.
        auto view = ImageView::Builder(ResourceRef<const Image>(this))
            .SetViewType(*type)
            .SetBaseMipLevel(0)
            .SetMipLevelCount(coverage == ViewCoverage::eWholeImage ? _mipLevels : 1)
            .SetBaseArrayLayer(0)
            .SetArrayLayerCount(_arrayLayers)
            .Build();

        _defaultViews[slot] = std::move(view);
        return ResourceRef<const ImageView>(_defaultViews[slot]);
    }

    bool Image::IsFormatSupported(const kor::Image::Format format, const Flags<Usage> usage)
    {
        // No device, no answer — and "no" is the safe one: a caller choosing a format from what is
        // supported would otherwise pick something that cannot be created a moment later.
        if (!Context::HasDevice()) return false;

        if (Context::ActiveAPI() == API::eVulkan)
            return vk::Image::isFormatSupported(format, usage);
        return false;
    }

    bool Image::IsBlockCompressed(const kor::Image::Format format)
    {
        switch (format)
        {
        case Format::eBC1_RGB_UNORM:   case Format::eBC1_RGB_SRGB:
        case Format::eBC1_RGBA_UNORM:  case Format::eBC1_RGBA_SRGB:
        case Format::eBC2_UNORM:       case Format::eBC2_SRGB:
        case Format::eBC3_UNORM:       case Format::eBC3_SRGB:
        case Format::eBC4_UNORM:       case Format::eBC4_SNORM:
        case Format::eBC5_UNORM:       case Format::eBC5_SNORM:
        case Format::eBC6H_UFLOAT:     case Format::eBC6H_SFLOAT:
        case Format::eBC7_UNORM:       case Format::eBC7_SRGB:
        case Format::eASTC_4x4_UNORM:  case Format::eASTC_4x4_SRGB:
        case Format::eASTC_6x6_UNORM:  case Format::eASTC_6x6_SRGB:
        case Format::eASTC_8x8_UNORM:  case Format::eASTC_8x8_SRGB:
        case Format::eETC2_RGB8_UNORM: case Format::eETC2_RGB8_SRGB:
        case Format::eETC2_RGBA8_UNORM:case Format::eETC2_RGBA8_SRGB:
        case Format::eEAC_R11_UNORM:   case Format::eEAC_R11_SNORM:
        case Format::eEAC_RG11_UNORM:  case Format::eEAC_RG11_SNORM:
            return true;
        default:
            return false;
        }
    }

    kor::UVec2 Image::BlockExtent(const kor::Image::Format format)
    {
        switch (format)
        {
        // ASTC is the only family here with a choice of block size, and the format names it.
        case Format::eASTC_6x6_UNORM: case Format::eASTC_6x6_SRGB:
            return { 6, 6 };
        case Format::eASTC_8x8_UNORM: case Format::eASTC_8x8_SRGB:
            return { 8, 8 };
        default:
            // Every other compressed format is 4x4; an uncompressed one is its own texel, which
            // makes the block arithmetic in sizeOfRegion the same code for both.
            return IsBlockCompressed(format) ? kor::UVec2{ 4, 4 } : kor::UVec2{ 1, 1 };
        }
    }

    kor::u32 Image::BlockSize(const kor::Image::Format format)
    {
        switch (format)
        {
        // The 8-byte half of the family: three or one channel, no independent alpha.
        case Format::eBC1_RGB_UNORM:   case Format::eBC1_RGB_SRGB:
        case Format::eBC1_RGBA_UNORM:  case Format::eBC1_RGBA_SRGB:
        case Format::eBC4_UNORM:       case Format::eBC4_SNORM:
        case Format::eETC2_RGB8_UNORM: case Format::eETC2_RGB8_SRGB:
        case Format::eEAC_R11_UNORM:   case Format::eEAC_R11_SNORM:
            return 8;
        // Everything else compressed is 16 bytes a block, whatever its block covers.
        case Format::eBC2_UNORM:       case Format::eBC2_SRGB:
        case Format::eBC3_UNORM:       case Format::eBC3_SRGB:
        case Format::eBC5_UNORM:       case Format::eBC5_SNORM:
        case Format::eBC6H_UFLOAT:     case Format::eBC6H_SFLOAT:
        case Format::eBC7_UNORM:       case Format::eBC7_SRGB:
        case Format::eASTC_4x4_UNORM:  case Format::eASTC_4x4_SRGB:
        case Format::eASTC_6x6_UNORM:  case Format::eASTC_6x6_SRGB:
        case Format::eASTC_8x8_UNORM:  case Format::eASTC_8x8_SRGB:
        case Format::eETC2_RGBA8_UNORM:case Format::eETC2_RGBA8_SRGB:
        case Format::eEAC_RG11_UNORM:  case Format::eEAC_RG11_SNORM:
            return 16;
        default:
            // Uncompressed: one texel is the block.
            return ChannelSize(format) * ChannelCount(format);
        }
    }

    kor::u64 Image::SizeOfRegion(const kor::Image::Format format, const kor::UVec3 extent,
                                 const kor::u32 layerCount)
    {
        const auto block = BlockExtent(format);
        // Round up: a 5-texel row of a 4x4 format still costs two blocks, and a buffer sized for
        // one and a quarter would be short.
        const kor::u64 blocksX = (static_cast<kor::u64>(extent.x) + block.x - 1) / block.x;
        const kor::u64 blocksY = (static_cast<kor::u64>(extent.y) + block.y - 1) / block.y;
        const kor::u64 depth = std::max(1u, extent.z);
        const kor::u64 layers = std::max(1u, layerCount);

        return blocksX * blocksY * depth * layers * BlockSize(format);
    }

    Image::Image(const Builder& createInfo) :
        _isPerFrame(createInfo.isPerFrame),
        _sharedAcrossQueues(createInfo.sharedAcrossQueues),
        _type(createInfo.type),
        _format(createInfo.format),
        _extent(createInfo.extent),
        _mipLevels(createInfo.mipLevels),
        _arrayLayers(createInfo.arrayLayers),
        _sampleCount(createInfo.sampleCount),
        _usage(createInfo.usage) {
        if (_mipLevels == 0) {
            _mipLevels = 1 + static_cast<kor::u32>(std::floor(std::log2(std::max(_extent.x, std::max(_extent.y, _extent.z)))));
        }
    }

    bool IsDepthStencilFormat(const Image::Format format)
    {
        switch (format)
        {
        case Image::Format::eD16_UNORM:
        case Image::Format::eD24_UNORM_S8_UINT:
        case Image::Format::eD32_SFLOAT:
        case Image::Format::eD32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
        }
    }

    bool IsStencilFormat(Image::Format format)
    {
        switch (format)
        {
        case Image::Format::eD24_UNORM_S8_UINT:
        case Image::Format::eD32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
        }
    }
} // Koral