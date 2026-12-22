// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/Core/ImageScale.h>

#if defined(TLRENDER_FFMPEG)
extern "C"
{
#include <libswscale/swscale.h>
}
#endif // TLRENDER_FFMPEG

#include <half.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

namespace tl
{
    namespace
    {
#if defined(TLRENDER_FFMPEG)
        AVPixelFormat fromImageType(ftk::ImageType value)
        {
            AVPixelFormat out = AV_PIX_FMT_NONE;
            switch (value)
            {
            case ftk::ImageType::L_U8: out = AV_PIX_FMT_GRAY8; break;
            case ftk::ImageType::L_U16: out = AV_PIX_FMT_GRAY16; break;
            case ftk::ImageType::L_F16: out = AV_PIX_FMT_GRAYF16; break;
            case ftk::ImageType::L_F32: out = AV_PIX_FMT_GRAYF32; break;

            case ftk::ImageType::LA_U8: out = AV_PIX_FMT_YA8; break;
            case ftk::ImageType::LA_U16: out = AV_PIX_FMT_YA16; break;

            case ftk::ImageType::RGB_U8: out = AV_PIX_FMT_RGB24; break;
            case ftk::ImageType::RGB_U16: out = AV_PIX_FMT_RGB48; break;
            case ftk::ImageType::RGB_F16: out = AV_PIX_FMT_RGBF16; break;
            case ftk::ImageType::RGB_F32: out = AV_PIX_FMT_RGBF32; break;

            case ftk::ImageType::RGBA_U8: out = AV_PIX_FMT_RGBA; break;
            case ftk::ImageType::RGBA_U16: out = AV_PIX_FMT_RGBA64; break;
            case ftk::ImageType::RGBA_F16: out = AV_PIX_FMT_RGBAF16; break;
            case ftk::ImageType::RGBA_F32: out = AV_PIX_FMT_RGBAF32; break;

            case ftk::ImageType::YUV_420P_U8: out = AV_PIX_FMT_YUV420P; break;
            case ftk::ImageType::YUV_422P_U8: out = AV_PIX_FMT_YUV422P; break;
            case ftk::ImageType::YUV_444P_U8: out = AV_PIX_FMT_YUV444P; break;
            case ftk::ImageType::YUV_420P_U16: out = AV_PIX_FMT_YUV420P16; break;
            case ftk::ImageType::YUV_422P_U16: out = AV_PIX_FMT_YUV422P16; break;
            case ftk::ImageType::YUV_444P_U16: out = AV_PIX_FMT_YUV444P16; break;

            case ftk::ImageType::YUV_420SP_U8: out = AV_PIX_FMT_NV12; break;
            case ftk::ImageType::YUV_420SP_U16: out = AV_PIX_FMT_P016; break;

            // Planar half float. FFmpeg orders the planes green, blue, red;
            // the planes are handed over in that order below.
            case ftk::ImageType::RGB_F16_P: out = AV_PIX_FMT_GBRPF16; break;

            // RGB_U10 is packed 10:10:10:2 with the red in the high bits,
            // which is not X2RGB10; the U32 types have no FFmpeg format.
            default: break;
            }
            return out;
        }

        //! The pixel format of an image, with the depth of its samples
        //! taken into account: 10 and 12-bit video kept in 16-bit words
        //! (ftk::ImageInfo::depth) has a format of its own, and read as
        //! 16 bits it would come out near black.
        AVPixelFormat fromImageInfo(ftk::ImageType type, int depth)
        {
            AVPixelFormat out = fromImageType(type);
            switch (type)
            {
            case ftk::ImageType::YUV_420P_U16:
                switch (depth)
                {
                case 9: out = AV_PIX_FMT_YUV420P9; break;
                case 10: out = AV_PIX_FMT_YUV420P10; break;
                case 12: out = AV_PIX_FMT_YUV420P12; break;
                case 14: out = AV_PIX_FMT_YUV420P14; break;
                default: break;
                }
                break;
            case ftk::ImageType::YUV_422P_U16:
                switch (depth)
                {
                case 9: out = AV_PIX_FMT_YUV422P9; break;
                case 10: out = AV_PIX_FMT_YUV422P10; break;
                case 12: out = AV_PIX_FMT_YUV422P12; break;
                case 14: out = AV_PIX_FMT_YUV422P14; break;
                default: break;
                }
                break;
            case ftk::ImageType::YUV_444P_U16:
                switch (depth)
                {
                case 9: out = AV_PIX_FMT_YUV444P9; break;
                case 10: out = AV_PIX_FMT_YUV444P10; break;
                case 12: out = AV_PIX_FMT_YUV444P12; break;
                case 14: out = AV_PIX_FMT_YUV444P14; break;
                default: break;
                }
                break;
            default: break;
            }
            return out;
        }

        //! An image type swscale will take as input, for one it will not.
        //!
        //! Only RGBA_F32 needs this. Of everything mapped above it is the
        //! single type swscale has no input support for -- packed RGBA float
        //! is missing from its table, while RGB_F32 and RGBA_F16 beside it
        //! are there. Still missing upstream as of FFmpeg 9.0.2 and its
        //! master, so this is not waiting on a release.
        //!
        //! Half rather than sixteen bit integer: these are high dynamic range
        //! images, and integer would clamp everything above one before the
        //! image was scaled. Half cannot hold what is past its own range
        //! either, but that is far enough out to be beyond what a thumbnail
        //! says anything about.
        ftk::ImageType getScaleInputType(ftk::ImageType value)
        {
            return ftk::ImageType::RGBA_F32 == value ?
                ftk::ImageType::RGBA_F16 :
                value;
        }

        //! Narrow float samples to half. The images are the same size and
        //! channel count; only the depth differs.
        void toHalf(
            const std::shared_ptr<ftk::Image>& in,
            const std::shared_ptr<ftk::Image>& out)
        {
            const ftk::ImageInfo& info = in->getInfo();
            const size_t count =
                static_cast<size_t>(info.size.w) * info.size.h *
                ftk::getChannelCount(info.type);
            const float* p = reinterpret_cast<const float*>(in->getData());
            half* q = reinterpret_cast<half*>(out->getData());
            for (size_t i = 0; i < count; ++i)
            {
                q[i] = p[i];
            }
        }

        //! Fill the per plane pointers and strides for an image. The
        //! planar YUV types are stored plane after plane with no row
        //! padding; everything else is one plane with the row alignment
        //! from the layout. A vertical mirror is a negative stride from
        //! the last row.
        void getPlanes(
            const std::shared_ptr<ftk::Image>& image,
            uint8_t* planes[4],
            int strides[4])
        {
            const ftk::ImageInfo& info = image->getInfo();
            const size_t w = info.size.w;
            const size_t h = info.size.h;
            const size_t cw = (w + 1) / 2;
            const size_t ch = (h + 1) / 2;
            uint8_t* const data = image->getData();
            for (int i = 0; i < 4; ++i)
            {
                planes[i] = nullptr;
                strides[i] = 0;
            }
            size_t planeH[4] = { h, 0, 0, 0 };
            switch (info.type)
            {
            case ftk::ImageType::YUV_420P_U8:
                planes[0] = data;
                strides[0] = w;
                planes[1] = data + w * h;
                strides[1] = cw;
                planes[2] = planes[1] + cw * ch;
                strides[2] = cw;
                planeH[1] = ch;
                planeH[2] = ch;
                break;
            case ftk::ImageType::YUV_422P_U8:
                planes[0] = data;
                strides[0] = w;
                planes[1] = data + w * h;
                strides[1] = cw;
                planes[2] = planes[1] + cw * h;
                strides[2] = cw;
                planeH[1] = h;
                planeH[2] = h;
                break;
            case ftk::ImageType::YUV_444P_U8:
                planes[0] = data;
                strides[0] = w;
                planes[1] = data + w * h;
                strides[1] = w;
                planes[2] = planes[1] + w * h;
                strides[2] = w;
                planeH[1] = h;
                planeH[2] = h;
                break;
            case ftk::ImageType::YUV_420P_U16:
                planes[0] = data;
                strides[0] = w * 2;
                planes[1] = data + w * h * 2;
                strides[1] = cw * 2;
                planes[2] = planes[1] + cw * ch * 2;
                strides[2] = cw * 2;
                planeH[1] = ch;
                planeH[2] = ch;
                break;
            case ftk::ImageType::YUV_422P_U16:
                planes[0] = data;
                strides[0] = w * 2;
                planes[1] = data + w * h * 2;
                strides[1] = cw * 2;
                planes[2] = planes[1] + cw * h * 2;
                strides[2] = cw * 2;
                planeH[1] = h;
                planeH[2] = h;
                break;
            case ftk::ImageType::YUV_444P_U16:
                planes[0] = data;
                strides[0] = w * 2;
                planes[1] = data + w * h * 2;
                strides[1] = w * 2;
                planes[2] = planes[1] + w * h * 2;
                strides[2] = w * 2;
                planeH[1] = h;
                planeH[2] = h;
                break;
            case ftk::ImageType::YUV_420SP_U8:
                planes[0] = data;
                strides[0] = w;
                planes[1] = data + w * h;
                strides[1] = cw * 2;
                planeH[1] = ch;
                break;
            case ftk::ImageType::YUV_420SP_U16:
                planes[0] = data;
                strides[0] = w * 2;
                planes[1] = data + w * h * 2;
                strides[1] = cw * 2 * 2;
                planeH[1] = ch;
                break;
            case ftk::ImageType::RGB_F16_P:
            {
                // Stored red, green, blue. FFmpeg wants green, blue, red.
                const size_t plane = w * h * 2;
                planes[0] = data + plane;
                planes[1] = data + plane * 2;
                planes[2] = data;
                strides[0] = w * 2;
                strides[1] = w * 2;
                strides[2] = w * 2;
                planeH[1] = h;
                planeH[2] = h;
                break;
            }
            default:
                planes[0] = data;
                strides[0] = info.getByteCount() / h;
                break;
            }
            if (info.layout.mirror.y)
            {
                for (int i = 0; i < 4 && planes[i]; ++i)
                {
                    planes[i] += (planeH[i] - 1) * strides[i];
                    strides[i] = -strides[i];
                }
            }
        }
#endif // TLRENDER_FFMPEG
    }

    struct ImageScale::Private
    {
        ftk::ImageInfo inputInfo;
        ftk::ImageInfo outputInfo;
#if defined(TLRENDER_FFMPEG)
        SwsContext* swsContext = nullptr;
        //! What the input is converted to when swscale will not take it as
        //! it is. Invalid when the input needs no conversion.
        ftk::ImageInfo stagingInfo;
        std::shared_ptr<ftk::Image> staging;
#endif // TLRENDER_FFMPEG
    };

    void ImageScale::_init(
        const ftk::ImageInfo& inputInfo,
        const ftk::ImageInfo& outputInfo)
    {
        FTK_P();
        p.inputInfo = inputInfo;
        p.outputInfo = outputInfo;
#if defined(TLRENDER_FFMPEG)
        if (p.inputInfo.isValid() && p.outputInfo.isValid())
        {
            const ftk::ImageType inputType = getScaleInputType(p.inputInfo.type);
            if (inputType != p.inputInfo.type)
            {
                p.stagingInfo = p.inputInfo;
                p.stagingInfo.type = inputType;
            }
            p.swsContext = sws_getContext(
                p.inputInfo.size.w,
                p.inputInfo.size.h,
                fromImageInfo(inputType, inputType == p.inputInfo.type ? p.inputInfo.depth : 0),
                p.outputInfo.size.w,
                p.outputInfo.size.h,
                fromImageInfo(p.outputInfo.type, p.outputInfo.depth),
                SWS_AREA,
                nullptr,
                nullptr,
                nullptr);
            if (p.swsContext)
            {
                const auto swsColorspace = [](ftk::YUVCoefficients value)
                {
                    int out = SWS_CS_ITU709;
                    switch (value)
                    {
                    case ftk::YUVCoefficients::BT601: out = SWS_CS_ITU601; break;
                    case ftk::YUVCoefficients::BT2020: out = SWS_CS_BT2020; break;
                    default: break;
                    }
                    return out;
                };
                sws_setColorspaceDetails(
                    p.swsContext,
                    sws_getCoefficients(swsColorspace(p.inputInfo.yuvCoefficients)),
                    ftk::VideoLevels::FullRange == p.inputInfo.videoLevels ? 1 : 0,
                    sws_getCoefficients(swsColorspace(p.outputInfo.yuvCoefficients)),
                    ftk::VideoLevels::FullRange == p.outputInfo.videoLevels ? 1 : 0,
                    0,
                    1 << 16,
                    1 << 16);
            }
        }
#endif // TLRENDER_FFMPEG
    }

    ImageScale::ImageScale() :
        _p(new Private())
    {
    }

    ImageScale::~ImageScale()
    {
        FTK_P();
#if defined(TLRENDER_FFMPEG)
        if (p.swsContext)
        {
            sws_freeContext(p.swsContext);
        }
#endif // TLRENDER_FFMPEG
    }

    std::shared_ptr<ImageScale> ImageScale::create(
        const ftk::ImageInfo& inputInfo,
        const ftk::ImageInfo& outputInfo)
    {
        auto out = std::shared_ptr<ImageScale>(new ImageScale);
        out->_init(inputInfo, outputInfo);
        return out;
    }

    const ftk::ImageInfo& ImageScale::getInputInfo() const
    {
        return _p->inputInfo;
    }

    const ftk::ImageInfo& ImageScale::getOutputInfo() const
    {
        return _p->outputInfo;
    }

    bool ImageScale::isValid() const
    {
#if defined(TLRENDER_FFMPEG)
        return _p->swsContext != nullptr;
#else // TLRENDER_FFMPEG
        return false;
#endif // TLRENDER_FFMPEG
    }

    std::shared_ptr<ftk::Image> ImageScale::process(
        const std::shared_ptr<ftk::Image>& value)
    {
        FTK_P();
        std::shared_ptr<ftk::Image> out;
#if defined(TLRENDER_FFMPEG)
        if (p.swsContext && value && value->getInfo() == p.inputInfo)
        {
            std::shared_ptr<ftk::Image> input = value;
            if (p.stagingInfo.isValid())
            {
                if (!p.staging)
                {
                    p.staging = ftk::Image::create(p.stagingInfo);
                }
                toHalf(value, p.staging);
                input = p.staging;
            }
            out = ftk::Image::create(p.outputInfo);
            uint8_t* inPlanes[4];
            int inStrides[4];
            getPlanes(input, inPlanes, inStrides);
            uint8_t* outPlanes[4];
            int outStrides[4];
            getPlanes(out, outPlanes, outStrides);
            sws_scale(
                p.swsContext,
                inPlanes,
                inStrides,
                0,
                p.inputInfo.size.h,
                outPlanes,
                outStrides);
        }
#endif // TLRENDER_FFMPEG
        return out;
    }

    namespace
    {
        //! A sample from zero to one. Anything that is not a number is zero:
        //! the comparison is written so that it fails for one.
        template<typename T>
        float toUnit(T value)
        {
            if constexpr (std::numeric_limits<T>::is_integer)
            {
                return static_cast<float>(
                    static_cast<double>(value) / std::numeric_limits<T>::max());
            }
            else
            {
                const float f = value;
                return f > 0.F ? std::min(f, 1.F) : 0.F;
            }
        }

        //! Where the samples of the output's pixels fall along one axis.
        std::vector<int> getSamplePositions(int in, int out, bool mirror)
        {
            const int count = out * imageSamples;
            std::vector<int> positions(count);
            for (int i = 0; i < count; ++i)
            {
                const int64_t p =
                    ((i * static_cast<int64_t>(2) + 1) * in) / (count * static_cast<int64_t>(2));
                positions[i] = static_cast<int>(mirror ? (in - 1 - p) : p);
            }
            return positions;
        }

        //! Average the samples. "get" reads the pixel of a row into four
        //! channels.
        template<typename Get>
        void sample(
            const ftk::ImageInfo& info,
            const uint8_t* data,
            size_t stride,
            const std::shared_ptr<ftk::Image>& out,
            const Get& get)
        {
            const ftk::Size2I& size = out->getSize();
            const std::vector<int> xs =
                getSamplePositions(info.size.w, size.w, info.layout.mirror.x);
            const std::vector<int> ys =
                getSamplePositions(info.size.h, size.h, info.layout.mirror.y);
            constexpr float scale = 255.F / (imageSamples * imageSamples);
            std::vector<float> sums(static_cast<size_t>(size.w) * 4);
            uint8_t* q = out->getData();
            for (int y = 0; y < size.h; ++y)
            {
                std::fill(sums.begin(), sums.end(), 0.F);
                for (int j = 0; j < imageSamples; ++j)
                {
                    const uint8_t* row = data + ys[y * imageSamples + j] * stride;
                    const int* x = xs.data();
                    for (float* s = sums.data(); s != sums.data() + sums.size(); s += 4)
                    {
                        for (int i = 0; i < imageSamples; ++i, ++x)
                        {
                            float v[4] = { 0.F, 0.F, 0.F, 1.F };
                            get(row, *x, v);
                            s[0] += v[0];
                            s[1] += v[1];
                            s[2] += v[2];
                            s[3] += v[3];
                        }
                    }
                }
                for (const float s : sums)
                {
                    *q++ = static_cast<uint8_t>(s * scale + .5F);
                }
            }
        }

        //! Interleaved samples of one type.
        template<typename T>
        void sampleInterleaved(
            const ftk::ImageInfo& info,
            const uint8_t* data,
            const std::shared_ptr<ftk::Image>& out)
        {
            const int channels = ftk::getChannelCount(info.type);
            sample(
                info, data, info.getByteCount() / info.size.h, out,
                [channels](const uint8_t* row, int x, float v[4])
                {
                    const T* p = reinterpret_cast<const T*>(row) +
                        static_cast<size_t>(x) * channels;
                    if (channels >= 3)
                    {
                        v[0] = toUnit(p[0]);
                        v[1] = toUnit(p[1]);
                        v[2] = toUnit(p[2]);
                    }
                    else
                    {
                        v[0] = v[1] = v[2] = toUnit(p[0]);
                    }
                    if (0 == channels % 2)
                    {
                        v[3] = toUnit(p[channels - 1]);
                    }
                });
        }
    }

    std::shared_ptr<ftk::Image> sampleImage(
        const std::shared_ptr<ftk::Image>& image,
        const ftk::Size2I& size)
    {
        if (!image || !image->isValid() || !size.isValid())
        {
            return nullptr;
        }
        const ftk::ImageInfo& info = image->getInfo();
        const uint8_t* data = image->getData();
        auto out = ftk::Image::create(size, ftk::ImageType::RGBA_U8);
        switch (info.type)
        {
        case ftk::ImageType::L_U8:
        case ftk::ImageType::LA_U8:
        case ftk::ImageType::RGB_U8:
        case ftk::ImageType::RGBA_U8:
            sampleInterleaved<uint8_t>(info, data, out);
            break;
        case ftk::ImageType::L_U16:
        case ftk::ImageType::LA_U16:
        case ftk::ImageType::RGB_U16:
        case ftk::ImageType::RGBA_U16:
            sampleInterleaved<uint16_t>(info, data, out);
            break;
        case ftk::ImageType::L_U32:
        case ftk::ImageType::LA_U32:
        case ftk::ImageType::RGB_U32:
        case ftk::ImageType::RGBA_U32:
            sampleInterleaved<uint32_t>(info, data, out);
            break;
        case ftk::ImageType::L_F16:
        case ftk::ImageType::LA_F16:
        case ftk::ImageType::RGB_F16:
        case ftk::ImageType::RGBA_F16:
            sampleInterleaved<half>(info, data, out);
            break;
        case ftk::ImageType::L_F32:
        case ftk::ImageType::LA_F32:
        case ftk::ImageType::RGB_F32:
        case ftk::ImageType::RGBA_F32:
            sampleInterleaved<float>(info, data, out);
            break;
        case ftk::ImageType::RGB_U10:
            sample(
                info, data, info.getByteCount() / info.size.h, out,
                [](const uint8_t* row, int x, float v[4])
                {
                    // Red in the high bits.
                    uint32_t p = 0;
                    std::memcpy(&p, row + static_cast<size_t>(x) * 4, 4);
                    v[0] = (p >> 22) / 1023.F;
                    v[1] = ((p >> 12) & 1023) / 1023.F;
                    v[2] = ((p >> 2) & 1023) / 1023.F;
                });
            break;
        case ftk::ImageType::RGB_F16_P:
        {
            const size_t plane = static_cast<size_t>(info.size.w) * info.size.h;
            sample(
                info, data, static_cast<size_t>(info.size.w) * 2, out,
                [plane](const uint8_t* row, int x, float v[4])
                {
                    const half* p = reinterpret_cast<const half*>(row) + x;
                    v[0] = toUnit(p[0]);
                    v[1] = toUnit(p[plane]);
                    v[2] = toUnit(p[plane * 2]);
                });
            break;
        }
        default: return nullptr;
        }
        return out;
    }
}
