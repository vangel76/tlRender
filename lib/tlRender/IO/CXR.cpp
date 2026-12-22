// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/IO/CXRPrivate.h>

#include <ImfDoubleAttribute.h>
#include <ImfFloatAttribute.h>
#include <ImfIntAttribute.h>
#include <ImfStringAttribute.h>

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>

namespace tl
{
    namespace cxr
    {
        namespace
        {
            typedef std::array<std::array<double, 3>, 3> M33D;
            typedef std::array<double, 3> V3D;

            std::optional<float> getNumber(const Imf::Header& header, const char* name)
            {
                std::optional<float> out;
                if (const auto* i = header.findTypedAttribute<Imf::FloatAttribute>(name))
                {
                    out = i->value();
                }
                else if (const auto* i = header.findTypedAttribute<Imf::IntAttribute>(name))
                {
                    out = static_cast<float>(i->value());
                }
                else if (const auto* i = header.findTypedAttribute<Imf::DoubleAttribute>(name))
                {
                    out = static_cast<float>(i->value());
                }
                return out;
            }

            float getNumber(const Imf::Header& header, const char* name, float defaultValue)
            {
                return getNumber(header, name).value_or(defaultValue);
            }

            bool isSet(const Imf::Header& header, const char* name)
            {
                return getNumber(header, name, 0.F) != 0.F;
            }

            // ---- The pipeline attribute

            std::vector<uint8_t> decodeBase64(const std::string& value)
            {
                std::vector<uint8_t> out;
                uint32_t bits = 0;
                int count = 0;
                for (const char c : value)
                {
                    uint32_t v = 0;
                    if (c >= 'A' && c <= 'Z') v = c - 'A';
                    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
                    else if (c >= '0' && c <= '9') v = c - '0' + 52;
                    else if ('+' == c) v = 62;
                    else if ('/' == c) v = 63;
                    else continue;
                    bits = ((bits & 0xFFFF) << 6) | v;
                    count += 6;
                    if (count >= 8)
                    {
                        count -= 8;
                        out.push_back(static_cast<uint8_t>(bits >> count));
                    }
                }
                return out;
            }

            //! Inflate the raw deflate stream at the start of the data.
            //! Nothing when there is none.
            std::string inflateRaw(const uint8_t* data, size_t size)
            {
                // Far more than a pipeline takes.
                const size_t max = 16 * 1024 * 1024;
                std::string out;
                z_stream z = {};
                if (inflateInit2(&z, -MAX_WBITS) != Z_OK)
                {
                    return out;
                }
                z.next_in = const_cast<Bytef*>(data);
                z.avail_in = static_cast<uInt>(size);
                int r = Z_OK;
                while (Z_OK == r && out.size() < max)
                {
                    char tmp[4096];
                    z.next_out = reinterpret_cast<Bytef*>(tmp);
                    z.avail_out = sizeof(tmp);
                    r = inflate(&z, Z_NO_FLUSH);
                    out.append(tmp, sizeof(tmp) - z.avail_out);
                }
                inflateEnd(&z);
                return Z_STREAM_END == r ? out : std::string();
            }

            const std::string operatorPrefix = "Chaos.";
            const std::string operatorSuffix = "Operator";
            const std::string dataName = "Operator.Data";

            struct Entity
            {
                std::string name;
                uint64_t id = 0;
                //! Where the bytes after the entity's name and ID start.
                size_t pos = 0;
            };

            //! Find the operators: the length of the name in a byte, the name,
            //! and an ID of eight bytes.
            std::vector<Entity> findEntities(const std::string& data)
            {
                std::vector<Entity> out;
                size_t i = 0;
                while (i + 10 < data.size())
                {
                    const size_t size = static_cast<uint8_t>(data[i]);
                    const size_t end = i + 1 + size + 8;
                    if (size > operatorPrefix.size() + operatorSuffix.size() &&
                        size <= 64 &&
                        end <= data.size() &&
                        0 == data.compare(i + 1, operatorPrefix.size(), operatorPrefix))
                    {
                        const std::string name = data.substr(
                            i + 1 + operatorPrefix.size(), size - operatorPrefix.size());
                        const size_t nameSize = name.size() - operatorSuffix.size();
                        if (0 == name.compare(nameSize, std::string::npos, operatorSuffix) &&
                            name.compare(0, 13, "IColorMapping") != 0 &&
                            std::all_of(name.begin(), name.end(), [](unsigned char c)
                                {
                                    return std::isalnum(c);
                                }))
                        {
                            Entity entity;
                            entity.name = name.substr(0, nameSize);
                            std::memcpy(&entity.id, data.data() + end - 8, 8);
                            entity.pos = end;
                            out.push_back(entity);
                            i = end;
                            continue;
                        }
                    }
                    ++i;
                }
                return out;
            }

            float getFloat(const std::string& data, size_t pos)
            {
                float out = 0.F;
                if (pos + 4 <= data.size())
                {
                    std::memcpy(&out, data.data() + pos, 4);
                }
                return out;
            }

            // ---- White balance

            M33D multiply(const M33D& a, const M33D& b)
            {
                M33D out = {};
                for (int i = 0; i < 3; ++i)
                {
                    for (int j = 0; j < 3; ++j)
                    {
                        for (int k = 0; k < 3; ++k)
                        {
                            out[i][j] += a[i][k] * b[k][j];
                        }
                    }
                }
                return out;
            }

            V3D multiply(const M33D& m, const V3D& v)
            {
                V3D out = {};
                for (int i = 0; i < 3; ++i)
                {
                    out[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
                }
                return out;
            }

            M33D invert(const M33D& m)
            {
                const double d =
                    m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                    m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
                M33D out = {};
                for (int r = 0; r < 3; ++r)
                {
                    for (int c = 0; c < 3; ++c)
                    {
                        const int r1 = (c + 1) % 3;
                        const int r2 = (c + 2) % 3;
                        const int c1 = (r + 1) % 3;
                        const int c2 = (r + 2) % 3;
                        out[r][c] = (m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1]) / d;
                    }
                }
                return out;
            }

            //! The color of a black body in XYZ, with a mean of one.
            V3D getBlackBody(double kelvin)
            {
                V3D out = {};
                for (size_t i = 0; i < cie1931.size(); ++i)
                {
                    const double um = (360.0 + 5.0 * i) * .001;
                    const double power =
                        5.0 / ((std::exp(14387.7695 / (um * kelvin)) - 1.0) * std::pow(um, 5.0));
                    for (int c = 0; c < 3; ++c)
                    {
                        out[c] += power * cie1931[i][c];
                    }
                }
                const double mean = (out[0] + out[1] + out[2]) / 3.0;
                for (auto& i : out)
                {
                    i /= mean;
                }
                return out;
            }

            //! Adapt from a color temperature to 6500K, in linear Rec.709.
            std::array<std::array<float, 3>, 3> getWhiteBalance(double kelvin)
            {
                const M33D bradford =
                { {
                    { .8951, .2664, -.1614 },
                    { -.7502, 1.7135, .0367 },
                    { .0389, -.0685, 1.0296 }
                } };
                const M33D bradfordInverse =
                { {
                    { .9869929, -.1470543, .1599627 },
                    { .4323053, .5183603, .0492912 },
                    { -.0085287, .0400428, .9684867 }
                } };
                const M33D rgbToXYZ =
                { {
                    { .4124564, .3575761, .1804375 },
                    { .2126729, .7151522, .0721750 },
                    { .0193339, .1191920, .9503041 }
                } };
                const M33D xyzToRGB =
                { {
                    { 3.2404542, -1.5371385, -.4985314 },
                    { -.9692660, 1.8760108, .0415560 },
                    { .0556434, -.2040259, 1.0572252 }
                } };
                const V3D to = multiply(bradford, getBlackBody(6500.0));
                const V3D from = multiply(bradford, getBlackBody(std::max(kelvin, 2000.0)));
                M33D scale = {};
                for (int i = 0; i < 3; ++i)
                {
                    scale[i][i] = to[i] / from[i];
                }
                const M33D m = multiply(
                    multiply(multiply(multiply(xyzToRGB, bradfordInverse), scale), bradford),
                    rgbToXYZ);
                std::array<std::array<float, 3>, 3> out = {};
                for (int i = 0; i < 3; ++i)
                {
                    for (int j = 0; j < 3; ++j)
                    {
                        out[i][j] = static_cast<float>(m[i][j]);
                    }
                }
                return out;
            }

            //! The older white balance: a gain for each channel.
            std::array<float, 3> getWhiteBalanceGains(double kelvin)
            {
                const M33D xyzToRGB =
                { {
                    { 3.2406, -1.5372, -.4986 },
                    { -.9689, 1.8758, .0415 },
                    { .0557, -.2040, 1.0570 }
                } };
                const V3D to = multiply(xyzToRGB, getBlackBody(6500.0));
                const V3D from = multiply(xyzToRGB, getBlackBody(kelvin));
                V3D gains = {};
                for (int i = 0; i < 3; ++i)
                {
                    gains[i] = to[i] / from[i];
                }
                const double mean = (gains[0] + gains[1] + gains[2]) / 3.0;
                std::array<float, 3> out;
                for (int i = 0; i < 3; ++i)
                {
                    out[i] = static_cast<float>(gains[i] / mean);
                }
                return out;
            }

            // ---- Operators

            //! A power by polynomials. An exponent of one is not quite the
            //! identity, and the renderer's files have the difference.
            inline float powApprox(float x, float e)
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &x, 4);
                const uint32_t mantissaBits = (bits & 0x007fffff) | 0x3f800000;
                float m = 0.F;
                std::memcpy(&m, &mantissaBits, 4);
                const float exponent = static_cast<float>(
                    static_cast<int>((bits & 0x7f800000) >> 23) - 127);
                const float log2 =
                    ((((.0596515499F * m - .465725631F) * m + 1.48116648F) * m -
                    2.52074957F) * m + 2.88827038F) * (m - 1.F) + exponent;
                const float y = std::max(std::min(log2 * e, 129.F), -126.999992F);
                const int i = static_cast<int>(std::floor(y));
                const float f = y - i;
                const float p = ((.0780245215F * f + .226067156F) * f + .695833564F) * f + .999925196F;
                const uint32_t scaleBits = static_cast<uint32_t>(std::min(i + 127, 255)) << 23;
                float scale = 0.F;
                std::memcpy(&scale, &scaleBits, 4);
                return p * scale;
            }

            inline float cubic(const float c[4], float x)
            {
                return c[0] + x * (c[1] + x * (c[2] + x * c[3]));
            }

            //! Contrast about the middle of an encoded range. What is outside
            //! of zero to one is left alone.
            class Contrast
            {
            public:
                explicit Contrast(float value) :
                    _more(value >= 1.F)
                {
                    _slope = _more ? -value : ((value - 1.F) * 10.F);
                    const float e = std::exp(_slope * -.5F);
                    _scale = .5F / (.5F - 1.F / (e + 1.F));
                    _offset = .5F - _scale * .5F;
                    const float limit = std::exp(_slope * .5F);
                    _min = std::min(limit, 1.F / limit);
                    _max = std::max(limit, 1.F / limit);
                }

                float operator () (float x) const
                {
                    static const float encodeN[] = { .00817682222F, 1.77772963F, 17.4441338F, 13.8557377F };
                    static const float encodeD[] = { .00933550391F, 1.72200322F, 11.9603453F, 3.95005584F };
                    static const float decodeN[] = { .182299882F, .512187958F, .634053409F, 3.80483222F };
                    static const float decodeD[] = { 1.27901232F, 3.63386488F, -.524143577F, .104376644F };
                    if (x <= 1e-6F || x >= .999999F)
                    {
                        return x;
                    }
                    const float z = cubic(encodeN, x) / cubic(encodeD, x) - .875795603F;
                    const float f = _more ?
                        (_scale / (1.F + std::exp(_slope * (z - .5F))) + _offset) :
                        (std::log(std::clamp(_scale / (z - _offset) - 1.F, _min, _max)) / _slope + .5F);
                    return std::max(0.F, cubic(decodeN, f) / cubic(decodeD, f) - .142508134F);
                }

            private:
                bool _more = false;
                float _slope = 0.F;
                float _scale = 0.F;
                float _offset = 0.F;
                float _min = 0.F;
                float _max = 0.F;
            };

            inline float hueToChannel(float hue)
            {
                const float f = hue - std::floor(hue);
                return std::clamp(std::abs(f * 6.F - 3.F) - 1.F, 0.F, 1.F);
            }

            //! Add to the saturation, keeping the hue and the value.
            inline void saturate(float& r, float& g, float& b, float amount)
            {
                const float max = std::max(std::max(r, g), b);
                const float d = max - std::min(std::min(r, g), b);
                const float s = 0.F == max ? 0.F : (d / max);
                if (!(s > 1e-4F))
                {
                    return;
                }
                float h = 0.F;
                if (max == r)
                {
                    h = (g - b) / d;
                    if (h < 0.F)
                    {
                        h += 6.F;
                    }
                }
                else if (max == g)
                {
                    h = (b - r) / d + 2.F;
                }
                else
                {
                    h = (r - g) / d + 4.F;
                }
                h /= 6.F;
                const float s2 = std::max(0.F, s + amount);
                r = std::max(0.F, max * (1.F + s2 * (hueToChannel(h) - 1.F)));
                g = std::max(0.F, max * (1.F + s2 * (hueToChannel(h + 2.F / 3.F) - 1.F)));
                b = std::max(0.F, max * (1.F + s2 * (hueToChannel(h + 1.F / 3.F) - 1.F)));
            }

            inline float acesCurve(float v)
            {
                return ((v + .0245786F) * v - .000090537F) /
                    (v * (.983729F * v + .432951F) + .238081F);
            }

            //! Mix with a fit of the ACES output transform.
            inline void aces(float& r, float& g, float& b, float amount)
            {
                const float x = acesCurve(.59719F * r + .35458F * g + .04823F * b);
                const float y = acesCurve(.07600F * r + .90834F * g + .01566F * b);
                const float z = acesCurve(.02840F * r + .13383F * g + .83777F * b);
                const float keep = 1.F - amount;
                r = std::clamp(1.60475F * x - .53108F * y - .07367F * z, 0.F, 1.F) * amount + r * keep;
                g = std::clamp(-.10208F * x + 1.10813F * y - .00605F * z, 0.F, 1.F) * amount + g * keep;
                b = std::clamp(-.00327F * x - .07276F * y + 1.07602F * z, 0.F, 1.F) * amount + b * keep;
            }

            //! What the bloom threshold is before the color mapping: a gray
            //! taken back through the exposure and the white balance.
            float getBloomThreshold(const std::vector<Step>& steps, float value)
            {
                V3D v;
                v.fill(std::max(0.F, value));
                for (auto i = steps.rbegin(); i != steps.rend(); ++i)
                {
                    switch (i->op)
                    {
                    case Operator::SimpleExposure:
                        for (auto& j : v) { j /= i->value; }
                        break;
                    case Operator::PhotographicExposure:
                        for (auto& j : v) { j /= i->defaultGain; }
                        break;
                    case Operator::WhiteBalance:
                    case Operator::Tint:
                        for (int c = 0; c < 3; ++c)
                        {
                            v[c] = i->rgb[c] > 0.F ? (v[c] / i->rgb[c]) : 0.0;
                        }
                        break;
                    case Operator::WhiteBalanceImproved:
                    {
                        M33D m;
                        for (int r = 0; r < 3; ++r)
                        {
                            for (int c = 0; c < 3; ++c)
                            {
                                m[r][c] = i->matrix[r][c];
                            }
                        }
                        v = multiply(invert(m), v);
                        for (auto& j : v) { j = std::max(0.0, j); }
                        break;
                    }
                    default: break;
                    }
                }
                return static_cast<float>((v[0] + v[1] + v[2]) / 3.0);
            }

            // ---- Sharpen and blur

            //! A box a whole number of pixels wide with a fraction of a pixel
            //! at each end. A few passes of it are close to a Gaussian.
            std::vector<float> getBoxKernel(float radius, int minSize)
            {
                const float s = radius + .5F;
                const float limit = static_cast<float>(std::max(0, minSize - 3) / 2);
                const float rf = std::min(std::sqrt(s * s / 3.F + 1.F) * .5F - .5F, limit);
                const float a = rf + rf + 1.F;
                const float variance = (a * a - 1.F) / 12.F;
                const int r = static_cast<int>(rf);
                const float fr = static_cast<float>(r);
                const float b = fr + 1.F;
                const float alpha =
                    (1.F / 6.F) / (variance - b * b) * (b * fr - variance * 3.F) * (fr + fr + 1.F);
                const float scale = 1.F / (alpha + alpha + fr + fr + 1.F);
                std::vector<float> out(2 * static_cast<size_t>(r) + 3, scale);
                out.front() = alpha * scale;
                out.back() = alpha * scale;
                return out;
            }

            void blur(std::vector<float>& plane, int w, int h, float radius, int threads)
            {
                const int passes = 4;
                const std::vector<float> kernel = getBoxKernel(radius, std::min(w, h));
                const int size = static_cast<int>(kernel.size());
                const int r = size / 2;
                parallelFor(h, threads, [&](int y0, int y1)
                    {
                        std::vector<float> row(static_cast<size_t>(w) + 2 * r);
                        for (int y = y0; y < y1; ++y)
                        {
                            float* p = plane.data() + static_cast<size_t>(y) * w;
                            for (int pass = 0; pass < passes; ++pass)
                            {
                                std::fill(row.begin(), row.begin() + r, p[0]);
                                std::copy(p, p + w, row.begin() + r);
                                std::fill(row.end() - r, row.end(), p[w - 1]);
                                std::fill(p, p + w, 0.F);
                                for (int i = 0; i < size; ++i)
                                {
                                    const float k = kernel[i];
                                    const float* q = row.data() + i;
                                    for (int x = 0; x < w; ++x)
                                    {
                                        p[x] += k * q[x];
                                    }
                                }
                            }
                        }
                    });
                std::vector<float> tmp(plane.size());
                for (int pass = 0; pass < passes; ++pass)
                {
                    parallelFor(h, threads, [&](int y0, int y1)
                        {
                            for (int y = y0; y < y1; ++y)
                            {
                                float* p = tmp.data() + static_cast<size_t>(y) * w;
                                std::fill(p, p + w, 0.F);
                                for (int i = 0; i < size; ++i)
                                {
                                    const float k = kernel[i];
                                    const float* q = plane.data() +
                                        static_cast<size_t>(std::clamp(y + i - r, 0, h - 1)) * w;
                                    for (int x = 0; x < w; ++x)
                                    {
                                        p[x] += k * q[x];
                                    }
                                }
                            }
                        });
                    std::swap(plane, tmp);
                }
            }

            //! Both work on the picture as it is displayed.
            void sharpenAndBlur(
                std::vector<float>& plane,
                int w,
                int h,
                const Settings& settings,
                int threads)
            {
                const auto power = [&](float e)
                {
                    if (e != 1.F)
                    {
                        parallelFor(h, threads, [&](int y0, int y1)
                            {
                                float* p = plane.data() + static_cast<size_t>(y0) * w;
                                float* const end = plane.data() + static_cast<size_t>(y1) * w;
                                for (; p != end; ++p)
                                {
                                    *p = std::pow(std::max(0.F, *p), e);
                                }
                            });
                    }
                };
                power(1.F / settings.gamma);
                if (settings.blurRadius > 0.F)
                {
                    blur(plane, w, h, settings.blurRadius, threads);
                }
                if (settings.sharpenAmount > 0.F && settings.sharpenRadius > 0.F)
                {
                    std::vector<float> soft(plane.size());
                    std::transform(plane.begin(), plane.end(), soft.begin(), [](float v)
                        {
                            return std::clamp(v, 0.F, 1.F);
                        });
                    blur(soft, w, h, settings.sharpenRadius, threads);
                    const float amount = 2.F * settings.sharpenAmount;
                    for (size_t i = 0; i < plane.size(); ++i)
                    {
                        plane[i] = std::max(
                            0.F, (std::min(plane[i], 1.F) - soft[i]) * amount + plane[i]);
                    }
                }
                power(settings.gamma);
            }

            // ---- Chromatic aberration

            //! Smear red towards the center of the image, and blue away from
            //! it.
            void chromaticAberration(Planes& planes, int w, int h, float amount, int threads)
            {
                const float s = std::clamp(amount, -1.F, 1.F) * .0125F;
                if (!(std::abs(s) > 1e-5F))
                {
                    return;
                }
                for (int c = 0; c < 3; c += 2)
                {
                    const std::vector<float> in = planes[c];
                    const float direction = 0 == c ? -s : s;
                    parallelFor(h, threads, [&](int y0, int y1)
                        {
                            const auto sample = [&](float xs, float ys)
                            {
                                const int x = std::clamp(static_cast<int>(xs), 0, w - 1);
                                const int y = std::clamp(static_cast<int>(ys), 0, h - 1);
                                const int x1 = std::min(x + 1, w - 1);
                                const float* row = in.data() + static_cast<size_t>(y) * w;
                                const float* row1 = in.data() +
                                    static_cast<size_t>(std::min(y + 1, h - 1)) * w;
                                const float fx = xs - x;
                                const float fy = ys - y;
                                return
                                    (fx * row[x1] + (1.F - fx) * row[x]) * (1.F - fy) +
                                    (fx * row1[x1] + (1.F - fx) * row1[x]) * fy;
                            };
                            for (int y = y0; y < y1; ++y)
                            {
                                float* p = planes[c].data() + static_cast<size_t>(y) * w;
                                const float ky = (2.F * y - (h - 1)) * direction;
                                for (int x = 0; x < w; ++x)
                                {
                                    const float kx = (2.F * x - (w - 1)) * direction;
                                    float sum = 0.F;
                                    for (int i = 1; i <= 5; ++i)
                                    {
                                        const float t = i * .2F;
                                        sum += sample(x + kx * t, y + ky * t);
                                    }
                                    p[x] = std::max(0.F, sum * .2F);
                                }
                            }
                        });
                }
            }
        }

        const std::array<std::array<double, 3>, 95> cie1931 =
        { {
                { 0.0001299, 3.917e-06, 0.0006061 },
                { 0.0002321, 6.965e-06, 0.001086 },
                { 0.0004149, 1.239e-05, 0.001946 },
                { 0.0007416, 2.202e-05, 0.003486 },
                { 0.001368, 3.9e-05, 0.006450001 },
                { 0.002236, 6.4e-05, 0.01054999 },
                { 0.004243, 0.00012, 0.02005001 },
                { 0.00765, 0.000217, 0.03621 },
                { 0.01431, 0.000396, 0.06785001 },
                { 0.02319, 0.00064, 0.1102 },
                { 0.04351, 0.00121, 0.2074 },
                { 0.07763, 0.00218, 0.3713 },
                { 0.13438, 0.004, 0.6456 },
                { 0.21477, 0.0073, 1.0390501 },
                { 0.2839, 0.0116, 1.3856 },
                { 0.3285, 0.01684, 1.62296 },
                { 0.34828, 0.023, 1.74706 },
                { 0.34806, 0.0298, 1.7826 },
                { 0.3362, 0.038, 1.77211 },
                { 0.3187, 0.048, 1.7441 },
                { 0.2908, 0.06, 1.6692 },
                { 0.2511, 0.0739, 1.5281 },
                { 0.19536, 0.09098, 1.28764 },
                { 0.1421, 0.1126, 1.0419 },
                { 0.09564, 0.13902, 0.8129501 },
                { 0.05795001, 0.1693, 0.6162 },
                { 0.03201, 0.20802, 0.46518 },
                { 0.0147, 0.2586, 0.3533 },
                { 0.0049, 0.323, 0.272 },
                { 0.0024, 0.4073, 0.2123 },
                { 0.0093, 0.503, 0.1582 },
                { 0.0291, 0.6082, 0.1117 },
                { 0.06327, 0.71, 0.07824999 },
                { 0.1096, 0.7932, 0.05725001 },
                { 0.1655, 0.862, 0.04216 },
                { 0.2257499, 0.9148501, 0.02984 },
                { 0.2904, 0.954, 0.0203 },
                { 0.3597, 0.9803, 0.0134 },
                { 0.4334499, 0.9949501, 0.008749999 },
                { 0.5120501, 1.0, 0.005749999 },
                { 0.5945, 0.995, 0.0039 },
                { 0.6784, 0.9786, 0.002749999 },
                { 0.7621, 0.952, 0.0021 },
                { 0.8425, 0.9154, 0.0018 },
                { 0.9163, 0.87, 0.001650001 },
                { 0.9786, 0.8163, 0.0014 },
                { 1.0263, 0.757, 0.0011 },
                { 1.0567, 0.6949, 0.001 },
                { 1.0622, 0.631, 0.0008 },
                { 1.0456, 0.5668, 0.0006 },
                { 1.0026, 0.503, 0.00034 },
                { 0.9384, 0.4412, 0.00024 },
                { 0.8544499, 0.381, 0.00019 },
                { 0.7514, 0.321, 0.0001 },
                { 0.6424, 0.265, 4.999999e-05 },
                { 0.5419, 0.217, 3e-05 },
                { 0.4479, 0.175, 2e-05 },
                { 0.3608, 0.1382, 1e-05 },
                { 0.2835, 0.107, -1.905824131e-21 },
                { 0.2187, 0.0816, 0.0 },
                { 0.1649, 0.061, 0.0 },
                { 0.1212, 0.04458, 0.0 },
                { 0.0874, 0.032, 0.0 },
                { 0.0636, 0.0232, 0.0 },
                { 0.04677, 0.017, 0.0 },
                { 0.0329, 0.01192, 0.0 },
                { 0.0227, 0.00821, 0.0 },
                { 0.01584, 0.005723, 0.0 },
                { 0.01135916, 0.004102, 0.0 },
                { 0.008110916, 0.002929, 0.0 },
                { 0.005790346, 0.002091, 0.0 },
                { 0.004109457, 0.001484, 0.0 },
                { 0.002899327, 0.001047, 0.0 },
                { 0.00204919, 0.00074, 0.0 },
                { 0.001439971, 0.00052, 0.0 },
                { 0.0009999493, 0.0003611, 0.0 },
                { 0.0006900786, 0.0002492, 0.0 },
                { 0.0004760213, 0.0001719, 0.0 },
                { 0.0003323011, 0.00012, 0.0 },
                { 0.0002348261, 8.48e-05, 0.0 },
                { 0.0001661505, 6e-05, 0.0 },
                { 0.000117413, 4.24e-05, 0.0 },
                { 8.307527e-05, 3e-05, 0.0 },
                { 5.870652e-05, 2.12e-05, 0.0 },
                { 4.150994e-05, 1.499e-05, 0.0 },
                { 2.935326e-05, 1.06e-05, 0.0 },
                { 2.067383e-05, 7.4657e-06, 0.0 },
                { 1.455977e-05, 5.2578e-06, 0.0 },
                { 1.025398e-05, 3.7029e-06, 0.0 },
                { 7.221456e-06, 2.6078e-06, 0.0 },
                { 5.085868e-06, 1.8366e-06, 0.0 },
                { 3.581652e-06, 1.2934e-06, 0.0 },
                { 2.522525e-06, 9.1093e-07, 0.0 },
                { 1.776509e-06, 6.4153e-07, 0.0 },
                { 1.251141e-06, 4.5181e-07, 0.0 }
        } };

        void parallelFor(
            int count,
            int threads,
            const std::function<void(int, int)>& function)
        {
            threads = std::min(threads, count);
            if (threads <= 1)
            {
                if (count > 0)
                {
                    function(0, count);
                }
                return;
            }
            std::mutex mutex;
            std::exception_ptr error;
            const auto run = [&](int i)
            {
                try
                {
                    function(
                        static_cast<int>(static_cast<int64_t>(count) * i / threads),
                        static_cast<int>(static_cast<int64_t>(count) * (i + 1) / threads));
                }
                catch (...)
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    error = std::current_exception();
                }
            };
            std::vector<std::thread> workers;
            for (int i = 1; i < threads; ++i)
            {
                workers.emplace_back(run, i);
            }
            run(0);
            for (auto& i : workers)
            {
                i.join();
            }
            if (error)
            {
                std::rethrow_exception(error);
            }
        }

        std::vector<Step> getSteps(
            const std::string& value,
            float iso,
            float fStop,
            float shutter,
            std::vector<std::string>& notApplied)
        {
            // The operators are in one of the attribute's deflate streams.
            // Nothing says where they start, and most of the bytes that begin
            // one by chance do not end one: the stream with the most operators
            // in it, and the definitions of their data, is the one.
            const std::vector<uint8_t> blob = decodeBase64(value);
            std::string data;
            std::vector<Entity> found;
            for (size_t i = 0; i + 16 < blob.size(); ++i)
            {
                const std::string stream = inflateRaw(blob.data() + i, blob.size() - i);
                if (stream.find(dataName) != std::string::npos)
                {
                    const auto entities = findEntities(stream);
                    if (entities.size() > found.size())
                    {
                        data = stream;
                        found = entities;
                    }
                }
            }

            // An operator is named twice in a row, with the same ID.
            std::vector<Entity> entities;
            for (const auto& i : found)
            {
                if (entities.empty() || i.id != entities.back().id)
                {
                    entities.push_back(i);
                }
            }
            if (entities.empty())
            {
                notApplied.push_back("color mapping");
                return {};
            }

            // The operators are stored last to first. The data of one follows
            // the name of the next, and that of the last one the definitions,
            // after a byte that ends them: a hash of four bytes, whether it is
            // enabled, and its values.
            std::vector<Step> out;
            for (size_t i = entities.size(); i-- > 0; )
            {
                const size_t pos = i + 1 < entities.size() ?
                    entities[i + 1].pos :
                    (data.rfind(dataName) + dataName.size() + 1);
                const std::string& name = entities[i].name;
                const bool enabled = pos + 4 < data.size() && data[pos + 4] != 0;
                const float v = getFloat(data, pos + 5);
                Step step;
                step.value = v;
                // This one has no data, and is always enabled. The files are
                // linear, which is an exponent of one.
                if ("LinearToSrgb" == name)
                {
                    step.op = Operator::LinearToSrgb;
                    step.value = 1.F;
                    out.push_back(step);
                    continue;
                }
                if (!enabled)
                {
                    continue;
                }
                if ("SimpleExposure" == name)
                {
                    step.op = Operator::SimpleExposure;
                    step.value = std::exp2(v);
                }
                else if ("PhotographicExposure" == name)
                {
                    const auto gain = [](float iso, float fStop, float shutter)
                    {
                        return (683.F / 1.2F) * (iso / 100.F) / (shutter * fStop * fStop);
                    };
                    step.op = Operator::PhotographicExposure;
                    step.value = gain(iso, fStop, shutter);
                    step.defaultGain = gain(100.F, 16.F, 50.F);
                }
                else if ("WhiteBalanceImproved" == name)
                {
                    if (6500.F == v)
                    {
                        continue;
                    }
                    step.op = Operator::WhiteBalanceImproved;
                    step.matrix = getWhiteBalance(v);
                }
                else if ("WhiteBalance" == name)
                {
                    if (6500.F == v || !(v > 0.F))
                    {
                        continue;
                    }
                    step.op = Operator::WhiteBalance;
                    step.rgb = getWhiteBalanceGains(v);
                }
                else if ("GreenMagentaTint" == name)
                {
                    if (std::abs(v) < 1e-4F)
                    {
                        continue;
                    }
                    const float magenta = std::max(0.F, v);
                    const float green = std::max(0.F, -v);
                    const float keep = 1.F - std::abs(v);
                    const float a = green * .70710677F + magenta * 1.41421354F + keep;
                    const float b = green * 1.41421354F + magenta * .70710677F + keep;
                    step.op = Operator::GreenMagentaTint;
                    step.rgb = { a, b, a };
                }
                else if ("Tint" == name)
                {
                    step.op = Operator::Tint;
                    for (int c = 0; c < 3; ++c)
                    {
                        step.rgb[c] = getFloat(data, pos + 5 + c * 4);
                    }
                }
                else if ("Contrast" == name)
                {
                    if (1.F == v)
                    {
                        continue;
                    }
                    step.op = Operator::Contrast;
                }
                else if ("Saturation" == name)
                {
                    step.op = Operator::Saturation;
                }
                else if ("AcesOt" == name)
                {
                    step.op = Operator::AcesOt;
                }
                else
                {
                    notApplied.push_back(name);
                    continue;
                }
                out.push_back(step);
            }
            return out;
        }

        Settings getSettings(const Imf::Header& header)
        {
            Settings out;

            // A filter of zero is none, and leaves nothing to blend with.
            auto filter = getNumber(header, "corona.denoise.filtertype");
            if (!filter)
            {
                filter = getNumber(header, "corona.denoisingfilter");
            }
            out.denoise =
                getNumber(header, "corona.denoise.blendenabled", 1.F) != 0.F &&
                filter.value_or(1.F) != 0.F;
            out.denoiseAmount = getNumber(header, "corona.denoise.blendamount", 1.F);

            out.gamma = getNumber(header, "corona.cm.gamma", 2.2F);
            if (!(out.gamma > 0.F))
            {
                out.gamma = 1.F;
            }
            if (getNumber(header, "corona.cm.enabled", 1.F) != 0.F)
            {
                const auto* pipeline =
                    header.findTypedAttribute<Imf::StringAttribute>("corona.cm.pipeline");
                out.steps = getSteps(
                    pipeline ? pipeline->value() : std::string(),
                    getNumber(header, "corona.cm.iso", 100.F),
                    getNumber(header, "corona.cm.fstop", 16.F),
                    getNumber(header, "corona.cm.shutterspeed", 50.F),
                    out.notApplied);
            }

            if (isSet(header, "corona.bg.enabled"))
            {
                Bloom bloom;
                bloom.bloom = getNumber(header, "corona.bg.bloomintensity", bloom.bloom);
                bloom.glare = getNumber(header, "corona.bg.glareintensity", bloom.glare);
                bloom.threshold = getNumber(header, "corona.bg.threshold", bloom.threshold);
                bloom.streaks = static_cast<int>(getNumber(
                    header, "corona.bg.streakcount", static_cast<float>(bloom.streaks)));
                bloom.rotation = getNumber(header, "corona.bg.rotation", bloom.rotation);
                bloom.colorShift = getNumber(header, "corona.bg.colorshift", bloom.colorShift);
                bloom.colorIntensity = getNumber(header, "corona.bg.colorintensity", bloom.colorIntensity);
                bloom.streakBlur = getNumber(header, "corona.bg.streakblur", bloom.streakBlur);
                bloom.size = getNumber(header, "corona.bg.size", bloom.size);
                if (isSet(header, "corona.le.uselegacyeffect") ||
                    isSet(header, "corona.le.customaperture") ||
                    (bloom.glare > 0.F && bloom.streaks < 2) ||
                    !(bloom.size > 0.F && bloom.size <= 100.F))
                {
                    out.notApplied.push_back("bloom and glare");
                }
                else if (bloom.bloom > 0.F || bloom.glare > 0.F)
                {
                    out.bloom = bloom;
                }
            }

            if (isSet(header, "corona.sharp.blur.enable"))
            {
                out.sharpenAmount = getNumber(header, "corona.sharp.amount", 1.F);
                out.sharpenRadius = getNumber(header, "corona.sharp.radius", .5F);
                out.blurRadius = getNumber(header, "corona.blur.radius", 0.F);
            }
            if (isSet(header, "corona.chromab.enable"))
            {
                out.chromaticAberration = getNumber(header, "corona.chromab.amount", .5F);
            }

            const std::vector<std::pair<const char*, const char*> > left =
            {
                { "corona.autoadjust.on", "automatic exposure and white balance" },
                { "corona.cm.lightmixlmcount", "light mix" },
                { "corona.le.dust.enabled", "dust" },
                { "corona.le.scratches.enabled", "scratches" },
                { "corona.le.grating.enabled", "grating" },
                { "corona.le.occlusion.enabled", "occlusion" },
                { "corona.renderstamp.use", "render stamp" }
            };
            for (const auto& i : left)
            {
                if (isSet(header, i.first))
                {
                    out.notApplied.push_back(i.second);
                }
            }
            // The size, the region, and the factor.
            if (const auto* i = header.findTypedAttribute<Imf::StringAttribute>("corona.upscaling"))
            {
                std::istringstream ss(i->value());
                double v[7] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0 };
                for (auto& j : v)
                {
                    ss >> j;
                }
                if (ss && v[6] != 1.0)
                {
                    out.notApplied.push_back("upscaling");
                }
            }
            return out;
        }

        void colorMap(
            const std::vector<Step>& steps,
            float* r,
            float* g,
            float* b,
            size_t size)
        {
            for (size_t i = 0; i < size; ++i)
            {
                r[i] = std::max(0.F, r[i]);
                g[i] = std::max(0.F, g[i]);
                b[i] = std::max(0.F, b[i]);
            }
            for (const auto& step : steps)
            {
                const float v = step.value;
                switch (step.op)
                {
                case Operator::SimpleExposure:
                case Operator::PhotographicExposure:
                    for (size_t i = 0; i < size; ++i)
                    {
                        r[i] *= v;
                        g[i] *= v;
                        b[i] *= v;
                    }
                    break;
                case Operator::WhiteBalance:
                case Operator::Tint:
                    for (size_t i = 0; i < size; ++i)
                    {
                        r[i] *= step.rgb[0];
                        g[i] *= step.rgb[1];
                        b[i] *= step.rgb[2];
                    }
                    break;
                case Operator::WhiteBalanceImproved:
                {
                    const auto& m = step.matrix;
                    for (size_t i = 0; i < size; ++i)
                    {
                        const float x = r[i];
                        const float y = g[i];
                        const float z = b[i];
                        r[i] = std::max(0.F, m[0][0] * x + m[0][1] * y + m[0][2] * z);
                        g[i] = std::max(0.F, m[1][0] * x + m[1][1] * y + m[1][2] * z);
                        b[i] = std::max(0.F, m[2][0] * x + m[2][1] * y + m[2][2] * z);
                    }
                    break;
                }
                case Operator::GreenMagentaTint:
                    for (size_t i = 0; i < size; ++i)
                    {
                        r[i] = std::pow(r[i], step.rgb[0]);
                        g[i] = std::pow(g[i], step.rgb[1]);
                        b[i] = std::pow(b[i], step.rgb[2]);
                    }
                    break;
                case Operator::LinearToSrgb:
                    for (size_t i = 0; i < size; ++i)
                    {
                        r[i] = powApprox(r[i], v);
                        g[i] = powApprox(g[i], v);
                        b[i] = powApprox(b[i], v);
                    }
                    break;
                case Operator::Contrast:
                {
                    const Contrast contrast(v);
                    for (size_t i = 0; i < size; ++i)
                    {
                        r[i] = contrast(r[i]);
                        g[i] = contrast(g[i]);
                        b[i] = contrast(b[i]);
                    }
                    break;
                }
                case Operator::Saturation:
                    for (size_t i = 0; i < size; ++i)
                    {
                        saturate(r[i], g[i], b[i], v);
                    }
                    break;
                case Operator::AcesOt:
                    for (size_t i = 0; i < size; ++i)
                    {
                        aces(r[i], g[i], b[i], v);
                    }
                    break;
                }
            }
        }

        void process(Planes& planes, int w, int h, const Settings& settings, int threads)
        {
            if (w <= 0 || h <= 0)
            {
                return;
            }
            if (settings.bloom)
            {
                addBloom(
                    planes, w, h, settings.bloom.value(),
                    getBloomThreshold(settings.steps, settings.bloom->threshold),
                    threads);
            }
            // A run of rows at a time, which stays in the cache for all of the
            // steps.
            parallelFor(h, threads, [&](int y0, int y1)
                {
                    for (int y = y0; y < y1; ++y)
                    {
                        const size_t i = static_cast<size_t>(y) * w;
                        colorMap(
                            settings.steps,
                            planes[0].data() + i,
                            planes[1].data() + i,
                            planes[2].data() + i,
                            w);
                    }
                });
            if (settings.blurRadius > 0.F ||
                (settings.sharpenAmount > 0.F && settings.sharpenRadius > 0.F))
            {
                for (auto& plane : planes)
                {
                    sharpenAndBlur(plane, w, h, settings, threads);
                }
            }
            chromaticAberration(planes, w, h, settings.chromaticAberration, threads);
        }
    }
}
