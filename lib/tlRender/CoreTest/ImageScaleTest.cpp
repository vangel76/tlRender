// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/CoreTest/ImageScaleTest.h>

#include <tlRender/Core/ImageScale.h>

#include <ftk/Core/Assert.h>

#include <half.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace tl
{
    namespace core_tests
    {
        namespace
        {
            typedef std::array<float, 4> Color;

            template<typename T>
            void fill(const std::shared_ptr<ftk::Image>& image, const Color& color)
            {
                const ftk::ImageInfo& info = image->getInfo();
                const int channels = ftk::getChannelCount(info.type);
                const size_t stride = info.getByteCount() / info.size.h;
                for (int y = 0; y < info.size.h; ++y)
                {
                    T* p = reinterpret_cast<T*>(image->getData() + y * stride);
                    for (int x = 0; x < info.size.w; ++x)
                    {
                        for (int c = 0; c < channels; ++c)
                        {
                            const float v = color[
                                0 == channels % 2 && channels - 1 == c ? 3 : c];
                            if constexpr (std::numeric_limits<T>::is_integer)
                            {
                                *p++ = static_cast<T>(
                                    static_cast<double>(v) * std::numeric_limits<T>::max());
                            }
                            else
                            {
                                *p++ = v;
                            }
                        }
                    }
                }
            }

            // Whether each pixel is the color, to a step of the 8 bits.
            bool isColor(const std::shared_ptr<ftk::Image>& image, const Color& color)
            {
                bool out = image && ftk::ImageType::RGBA_U8 == image->getInfo().type;
                for (size_t i = 0; out && i < image->getByteCount(); ++i)
                {
                    out = std::abs(image->getData()[i] - color[i % 4] * 255.F) <= 1.F;
                }
                return out;
            }
        }

        ImageScaleTest::ImageScaleTest(const std::shared_ptr<ftk::Context>& context) :
            ITest(context, "core_tests::ImageScaleTest")
        {}

        std::shared_ptr<ImageScaleTest> ImageScaleTest::create(
            const std::shared_ptr<ftk::Context>& context)
        {
            return std::shared_ptr<ImageScaleTest>(new ImageScaleTest(context));
        }

        void ImageScaleTest::run()
        {
            _types();
            _positions();
        }

        void ImageScaleTest::_types()
        {
            // An odd width, for the types whose rows are padded.
            const ftk::Size2I in(101, 57);
            const ftk::Size2I size(16, 9);
            const Color color = { 1.F, .5F, .25F, .75F };
            const auto check = [&](ftk::ImageType type, const auto& fillFunc)
            {
                auto image = ftk::Image::create(in, type);
                fillFunc(image);
                const int channels = ftk::getChannelCount(type);
                Color expected = color;
                if (channels < 3)
                {
                    expected[1] = expected[2] = expected[0];
                }
                if (0 != channels % 2)
                {
                    expected[3] = 1.F;
                }
                const auto out = sampleImage(image, size);
                FTK_CHECK(out && size == out->getSize());
                FTK_CHECK(isColor(out, expected));
            };
            const auto u8 = [&](const auto& i) { fill<uint8_t>(i, color); };
            const auto u16 = [&](const auto& i) { fill<uint16_t>(i, color); };
            const auto u32 = [&](const auto& i) { fill<uint32_t>(i, color); };
            const auto f16 = [&](const auto& i) { fill<half>(i, color); };
            const auto f32 = [&](const auto& i) { fill<float>(i, color); };
            check(ftk::ImageType::L_U8, u8);
            check(ftk::ImageType::LA_U8, u8);
            check(ftk::ImageType::RGB_U8, u8);
            check(ftk::ImageType::RGBA_U8, u8);
            check(ftk::ImageType::L_U16, u16);
            check(ftk::ImageType::LA_U16, u16);
            check(ftk::ImageType::RGB_U16, u16);
            check(ftk::ImageType::RGBA_U16, u16);
            check(ftk::ImageType::RGB_U32, u32);
            check(ftk::ImageType::RGBA_F16, f16);
            check(ftk::ImageType::RGB_F32, f32);
            check(ftk::ImageType::RGB_F16_P, [&](const auto& image)
                {
                    half* p = reinterpret_cast<half*>(image->getData());
                    for (int c = 0; c < 3; ++c)
                    {
                        for (int i = 0; i < in.w * in.h; ++i)
                        {
                            *p++ = color[c];
                        }
                    }
                });
            check(ftk::ImageType::RGB_U10, [&](const auto& image)
                {
                    const uint32_t v = (1023u << 22) | (512u << 12) | (256u << 2);
                    for (size_t i = 0; i + 4 <= image->getByteCount(); i += 4)
                    {
                        std::memcpy(image->getData() + i, &v, 4);
                    }
                });

            // What is out of range, or not a number, is clamped.
            {
                auto image = ftk::Image::create(in, ftk::ImageType::RGBA_F32);
                fill<float>(image, {
                    100.F, -1.F, std::numeric_limits<float>::quiet_NaN(), 1.F });
                FTK_CHECK(isColor(sampleImage(image, size), { 1.F, 0.F, 0.F, 1.F }));
            }

            // YUV is left to the scaler, and nothing makes nothing.
            FTK_CHECK(!sampleImage(
                ftk::Image::create(64, 64, ftk::ImageType::YUV_420P_U8), size));
            FTK_CHECK(!sampleImage(nullptr, size));
        }

        void ImageScaleTest::_positions()
        {
            // A ramp to the right in red and down in green: the average of
            // the samples is the middle of what a pixel covers, mirrored when
            // the image's layout says so.
            const ftk::Size2I in(240, 120);
            const ftk::Size2I size(8, 4);
            for (const bool mirrorX : { false, true })
            {
                for (const bool mirrorY : { false, true })
                {
                    ftk::ImageInfo info(in, ftk::ImageType::RGB_U8);
                    info.layout.mirror = ftk::ImageMirror(mirrorX, mirrorY);
                    auto image = ftk::Image::create(info);
                    const size_t stride = info.getByteCount() / in.h;
                    for (int y = 0; y < in.h; ++y)
                    {
                        for (int x = 0; x < in.w; ++x)
                        {
                            uint8_t* p = image->getData() + y * stride + x * 3;
                            p[0] = static_cast<uint8_t>(x);
                            p[1] = static_cast<uint8_t>(y);
                            p[2] = 0;
                        }
                    }
                    const auto out = sampleImage(image, size);
                    bool same = true;
                    for (int y = 0; y < size.h; ++y)
                    {
                        for (int x = 0; x < size.w; ++x)
                        {
                            const uint8_t* p = out->getData() + (y * size.w + x) * 4;
                            const int cx = (mirrorX ? (size.w - 1 - x) : x) * 30 + 15;
                            const int cy = (mirrorY ? (size.h - 1 - y) : y) * 30 + 15;
                            same = same && std::abs(p[0] - cx) <= 1 && std::abs(p[1] - cy) <= 1;
                        }
                    }
                    FTK_CHECK(same);
                }
            }

            // Larger than the image, which repeats its pixels.
            auto pixel = ftk::Image::create(1, 1, ftk::ImageType::RGBA_U8);
            fill<uint8_t>(pixel, { 1.F, 0.F, 1.F, 1.F });
            FTK_CHECK(isColor(sampleImage(pixel, size), { 1.F, 0.F, 1.F, 1.F }));
        }
    }
}
