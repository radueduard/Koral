//
// Created by radue on 2/20/2026.
//


#include "../backends/vulkan/imageView.h"

#include <imageView.h>
#include <context.h>
#include <window.h>
#include <framebuffer.h>
#include <surface.h>

namespace kor
{
    ImageView::Builder::Builder(kor::ResourceRef<const Image> image) : image(image) {
        arrayLayerCount = image->ArrayLayers();
        mipLevelCount = image->MipLevels();
    }

    kor::Result<std::unique_ptr<ImageView>> ImageView::Builder::Create() const
    {
        BeginAttempt();
        Adopt(image, "image view's image");

        // What is not in the image, said here: handed on, the device reads past it.
        if (image.Get()) {
            if (mipLevelCount == 0 || baseMipLevel + static_cast<kor::u64>(mipLevelCount) > image->MipLevels())
                AddError(ErrorCode::eInvalidArgument, std::format("A view is of at least one mip level of its image's {}, and this one is of {} from level {}.",
                                                                  image->MipLevels(), mipLevelCount, baseMipLevel));
            if (arrayLayerCount == 0 || baseArrayLayer + static_cast<kor::u64>(arrayLayerCount) > image->ArrayLayers())
                AddError(ErrorCode::eInvalidArgument, std::format("A view is of at least one layer of its image's {}, and this one is of {} from layer {}.",
                                                                  image->ArrayLayers(), arrayLayerCount, baseArrayLayer));
            // A row is seen as rows, a picture as pictures and a volume as a volume. (A slice of a volume as a picture is the image's to allow.)
            const auto of = image->ImageType();
            const bool row = type == Type::e1D || type == Type::e1DArray, volume = type == Type::e3D;
            if (row != (of == Image::Type::e1D) || (volume && of != Image::Type::e3D))
                AddError(ErrorCode::eInvalidArgument, std::format("An image that is {} is not seen as {}.",
                                                                  of == Image::Type::e1D ? "a row (e1D)" : of == Image::Type::e2D ? "a picture (e2D)" : "a volume (e3D)",
                                                                  row ? "rows" : volume ? "a volume" : "pictures"));
        }

        if (auto v = Validate(); !v) return std::unexpected(v.error());

        const auto api = Context::ActiveAPI();
        if (api != API::eVulkan)
            return Fail(ErrorCode::eUnknownApi, "Unknown graphics API!");

        return Guard(ErrorCode::eBackend, [&]() -> std::unique_ptr<ImageView> {
            return kor::MakeBackendPtr<ImageView, vk::ImageView>(*this);
        });
    }

    kor::Resource<ImageView> ImageView::Builder::Build(const std::source_location where) const
    {
        return Materialize<ImageView>(*this, "ImageView", where);
    }

    ImageView::ImageView(const Builder& createInfo) :
        _image(createInfo.image),
        _isPerFrame(_image->IsPerFrame()),
        _viewType(createInfo.type),
        _baseMipLevel(createInfo.baseMipLevel),
        _mipLevelCount(createInfo.mipLevelCount),
        _baseArrayLayer(createInfo.baseArrayLayer),
        _arrayLayerCount(createInfo.arrayLayerCount),
        _componentMapping(createInfo.componentMapping) {}
}