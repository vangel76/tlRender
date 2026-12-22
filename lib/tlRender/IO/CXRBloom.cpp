// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/IO/CXRPrivate.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <list>
#include <mutex>

namespace tl
{
    namespace cxr
    {
        namespace
        {
            constexpr double pi = 3.14159265358979323846;

            // ---- Fourier transform

            //! Complex numbers, the real parts apart from the imaginary ones.
            struct Complex
            {
                Complex() {}
                explicit Complex(size_t size) : re(size), im(size) {}

                std::vector<float> re;
                std::vector<float> im;
            };

            //! Transforms of square images, the size a power of two.
            class FFT
            {
            public:
                explicit FFT(int size) :
                    _size(size),
                    _twiddles(size / 2)
                {
                    for (int i = 0; i < size / 2; ++i)
                    {
                        const double a = -2.0 * pi * i / size;
                        _twiddles.re[i] = static_cast<float>(std::cos(a));
                        _twiddles.im[i] = static_cast<float>(std::sin(a));
                    }
                }

                //! Transform in place, without scaling.
                void transform(Complex& data, bool inverse, int threads) const
                {
                    // Each pass transforms the columns and transposes, so two
                    // of them transform both ways and leave the image as it
                    // was turned.
                    Complex tmp(data.re.size());
                    _columns(data, tmp, inverse, threads);
                    _columns(tmp, data, inverse, threads);
                }

            private:
                //! How many columns are transformed at once. They stay in the
                //! cache together, and the arithmetic is on runs of them.
                static constexpr int _batch = 32;

                void _columns(const Complex& in, Complex& out, bool inverse, int threads) const
                {
                    const size_t n = _size;
                    parallelFor(_size / _batch, threads, [&](int b0, int b1)
                        {
                            Complex a(n * _batch);
                            Complex b(n * _batch);
                            for (int batch = b0; batch < b1; ++batch)
                            {
                                const size_t x = static_cast<size_t>(batch) * _batch;
                                for (size_t y = 0; y < n; ++y)
                                {
                                    std::copy_n(in.re.data() + y * n + x, _batch, a.re.data() + y * _batch);
                                    std::copy_n(in.im.data() + y * n + x, _batch, a.im.data() + y * _batch);
                                }
                                _transform(a, b, inverse);
                                for (size_t y = 0; y < n; ++y)
                                {
                                    for (size_t i = 0; i < _batch; ++i)
                                    {
                                        out.re[(x + i) * n + y] = a.re[y * _batch + i];
                                        out.im[(x + i) * n + y] = a.im[y * _batch + i];
                                    }
                                }
                            }
                        });
                }

                //! Radix 2 with the output in order. "tmp" is as large as the
                //! data.
                void _transform(Complex& data, Complex& tmp, bool inverse) const
                {
                    const size_t n = _size;
                    const float sign = inverse ? -1.F : 1.F;
                    for (size_t half = n / 2, stride = 1; half > 0; half /= 2, stride *= 2)
                    {
                        const size_t run = stride * _batch;
                        for (size_t i = 0; i < half; ++i)
                        {
                            const float wr = _twiddles.re[i * stride];
                            const float wi = _twiddles.im[i * stride] * sign;
                            const float* ar = data.re.data() + i * run;
                            const float* ai = data.im.data() + i * run;
                            const float* br = data.re.data() + (i + half) * run;
                            const float* bi = data.im.data() + (i + half) * run;
                            float* cr = tmp.re.data() + i * 2 * run;
                            float* ci = tmp.im.data() + i * 2 * run;
                            float* dr = cr + run;
                            float* di = ci + run;
                            for (size_t j = 0; j < run; ++j)
                            {
                                const float r = ar[j] - br[j];
                                const float m = ai[j] - bi[j];
                                cr[j] = ar[j] + br[j];
                                ci[j] = ai[j] + bi[j];
                                dr[j] = r * wr - m * wi;
                                di[j] = r * wi + m * wr;
                            }
                        }
                        std::swap(data, tmp);
                    }
                }

                int _size = 0;
                Complex _twiddles;
            };

            // ---- Kernel

            typedef std::array<float, 3> Color;

            constexpr int gridSize = 512;

            struct V2
            {
                float x = 0.F;
                float y = 0.F;
            };

            //! Draw a wedge of the aperture: the center and two neighboring
            //! corners. The blur rounds the edge between the corners.
            void drawWedge(
                std::vector<float>& grid,
                const V2& center,
                const V2& corner0,
                const V2& corner1,
                float blur)
            {
                const V2 a = { corner0.x - center.x, corner0.y - center.y };
                const V2 b = { corner1.x - center.x, corner1.y - center.y };
                V2 normal = { b.x + a.x, b.y + a.y };
                const float distance2 = (normal.y * normal.y + normal.x * normal.x) * .25F;
                const float distance = std::sqrt(distance2);
                normal.x *= .5F / distance;
                normal.y *= .5F / distance;
                const float radius = std::sqrt(a.y * a.y + a.x * a.x);
                const bool round = blur >= .001F;
                const float arc = round ? (radius / blur) : 0.F;
                const float arcCenter = round ?
                    (distance - std::sqrt((arc - radius) * (radius + arc) + distance2)) :
                    0.F;
                const float edge = std::sqrt(.5F);
                for (int y = 0; y < gridSize; ++y)
                {
                    for (int x = 0; x < gridSize; ++x)
                    {
                        const V2 p = { x - center.x, y - center.y };
                        if (a.y * p.x - a.x * p.y <= 0.F && b.y * p.x - b.x * p.y >= 0.F)
                        {
                            float d = 0.F;
                            if (round)
                            {
                                const float dx = p.x - normal.x * arcCenter;
                                const float dy = p.y - normal.y * arcCenter;
                                d = std::sqrt(dy * dy + dx * dx) - arc;
                            }
                            else
                            {
                                d = normal.y * p.y + normal.x * p.x - distance;
                            }
                            if (d < edge)
                            {
                                grid[static_cast<size_t>(y) * gridSize + x] =
                                    d <= -edge ? 1.F : ((edge - d) * edge);
                            }
                        }
                    }
                }
            }

            //! The glare is the diffraction of a polygonal aperture.
            void addGlare(std::vector<float>& grid, const Bloom& bloom, float amount)
            {
                std::vector<float> aperture(grid.size());
                const V2 center = { 255.5F, 255.5F };
                const int sides = bloom.streaks * 2;
                const auto corner = [&](int i)
                {
                    const float a = static_cast<float>(i * 2.0 * pi / sides);
                    return V2{ std::cos(a) * 153.6F + center.x, std::sin(a) * 153.6F + center.y };
                };
                for (int i = 0; i < sides; ++i)
                {
                    drawWedge(aperture, center, corner(i), corner(i + 1), bloom.streakBlur);
                }
                Complex data(grid.size());
                data.re = aperture;
                FFT(gridSize).transform(data, false, 1);
                const float scale = 1.F / (gridSize * gridSize);
                for (int y = 0; y < gridSize; ++y)
                {
                    for (int x = 0; x < gridSize; ++x)
                    {
                        const size_t i = static_cast<size_t>(y) * gridSize + x;
                        const size_t j =
                            static_cast<size_t>((y + gridSize / 2) % gridSize) * gridSize +
                            (x + gridSize / 2) % gridSize;
                        const float re = data.re[i] * scale;
                        const float im = data.im[i] * scale;
                        grid[j] += (re * re + im * im) * gridSize * amount;
                    }
                }
            }

            //! The bloom is a sum of Gaussians, each half as wide as the last.
            void addGaussians(std::vector<float>& grid, float amount)
            {
                for (int y = 0; y < gridSize; ++y)
                {
                    for (int x = 0; x < gridSize; ++x)
                    {
                        const float dx = x - 256.F;
                        const float dy = y - 256.F;
                        float g = std::exp((dy * dy + dx * dx) / -16384.F);
                        float weight = 1.9428093e-5F;
                        float sum = 0.F;
                        for (int i = 0; i < 13; ++i)
                        {
                            sum += weight * g;
                            weight *= 4.F;
                            g = g * g * g * g;
                        }
                        grid[static_cast<size_t>(y) * gridSize + x] += sum * amount;
                    }
                }
            }

            int ceilPositive(float value)
            {
                return static_cast<int>(std::ceil(value));
            }

            float fraction(float value)
            {
                return value - std::trunc(value);
            }

            constexpr float maxWaveScale = 1.8205128F;

            //! How much larger the kernel is for a wavelength, zero to one
            //! being the visible range.
            float getWaveScale(float value)
            {
                const float t = std::abs(value * 2.F - 1.F);
                return (1.F - t) + t * maxWaveScale;
            }

            //! A color for a wavelength.
            Color getWaveColor(float nm)
            {
                const float f = (nm - 360.F) * .2F;
                const size_t i = static_cast<size_t>(f);
                const float t = f - i;
                float xyz[3];
                for (int c = 0; c < 3; ++c)
                {
                    xyz[c] = static_cast<float>(
                        (1.F - t) * cie1931[i][c] + t * cie1931[i + 1][c]);
                }
                Color out;
                out[0] = std::max(0.F, 3.2406F * xyz[0] - 1.5372F * xyz[1] - .4986F * xyz[2]) / .580392F;
                out[1] = std::max(0.F, -.9689F * xyz[0] + 1.8758F * xyz[1] + .0415F * xyz[2]) / .447058F;
                out[2] = std::max(0.F, .0557F * xyz[0] - .2040F * xyz[1] + 1.0570F * xyz[2]) / .431372F;
                return out;
            }

            //! Spread the kernel into colors: a copy of it for each of a
            //! number of wavelengths, scaled and tinted.
            std::vector<Color> getSpectrum(
                const std::vector<float>& grid,
                float shift,
                int& size,
                int threads)
            {
                const float a = getWaveScale(fraction(shift + .5F));
                const float b = getWaveScale(fraction(shift));
                float offset = 0.F;
                if (shift >= .5F)
                {
                    size = ceilPositive(gridSize * maxWaveScale);
                    offset = (std::min(a, b) - 1.F) * .5F;
                }
                else
                {
                    size = std::max(ceilPositive(a * gridSize), ceilPositive(b * gridSize));
                }

                const int waves = 32;
                std::vector<Color> colors;
                std::vector<int> sizes;
                for (int i = 0; i < waves; ++i)
                {
                    colors.push_back(getWaveColor(390.F + i * 10.32258F));
                    sizes.push_back(std::min(size, ceilPositive(
                        (getWaveScale(fraction(i * .016129032F + shift)) - offset) * gridSize)));
                }

                std::vector<Color> out(static_cast<size_t>(size) * size, Color{});
                parallelFor(size, threads, [&](int y0, int y1)
                    {
                        for (int y = y0; y < y1; ++y)
                        {
                            for (int i = 0; i < waves; ++i)
                            {
                                const int s = sizes[i];
                                const int origin = (size - s) / 2;
                                if (y < origin || y >= origin + s)
                                {
                                    continue;
                                }
                                const float scale = (gridSize - 1) / static_cast<float>(s);
                                const float fy = (y - origin) * scale;
                                const int iy = static_cast<int>(fy);
                                const float ty = fy - iy;
                                const float* row0 = grid.data() + static_cast<size_t>(iy) * gridSize;
                                const float* row1 = row0 + gridSize;
                                Color* p = out.data() + static_cast<size_t>(y) * size + origin;
                                for (int x = 0; x < s; ++x, ++p)
                                {
                                    const float fx = x * scale;
                                    const int ix = static_cast<int>(fx);
                                    const float tx = fx - ix;
                                    const float v =
                                        ((1.F - tx) * row0[ix] + tx * row0[ix + 1]) * (1.F - ty) +
                                        ((1.F - tx) * row1[ix] + tx * row1[ix + 1]) * ty;
                                    for (int c = 0; c < 3; ++c)
                                    {
                                        (*p)[c] += v * colors[i][c];
                                    }
                                }
                            }
                        }
                    });
                return out;
            }

            //! A Gaussian blur, which leaves a black border as wide as its
            //! radius.
            void blur(std::vector<Color>& image, int size, int radius)
            {
                const float sigma = radius / 3.F;
                std::vector<float> weights;
                float sum = 0.F;
                for (int i = -radius; i <= radius; ++i)
                {
                    weights.push_back(std::exp(-(i * i) / (2.F * sigma * sigma)));
                    sum += weights.back();
                }
                for (const int step : { 1, size })
                {
                    const std::vector<Color> in = image;
                    std::fill(image.begin(), image.end(), Color{});
                    for (int y = radius; y < size - radius; ++y)
                    {
                        for (int x = radius; x < size - radius; ++x)
                        {
                            const size_t i = static_cast<size_t>(y) * size + x;
                            for (int j = -radius; j <= radius; ++j)
                            {
                                const float w = weights[j + radius] / sum;
                                const Color& v = in[i + static_cast<ptrdiff_t>(j) * step];
                                for (int c = 0; c < 3; ++c)
                                {
                                    image[i][c] += w * v[c];
                                }
                            }
                        }
                    }
                }
            }

            std::vector<Color> rotate(const std::vector<Color>& in, int size, float degrees)
            {
                const float a = static_cast<float>(degrees * -pi / 180.0);
                const float s = std::sin(a);
                const float c = std::cos(a);
                const float center = size * .5F;
                std::vector<Color> out(in.size(), Color{});
                for (int y = 0; y < size; ++y)
                {
                    for (int x = 0; x < size; ++x)
                    {
                        const float dx = x - center;
                        const float dy = y - center;
                        const float xs = dx * c + dy * s + center;
                        const float ys = dy * c - dx * s + center;
                        if (xs >= 0.F && ys >= 0.F && xs < size - 1 && ys < size - 1)
                        {
                            const int ix = static_cast<int>(xs);
                            const int iy = static_cast<int>(ys);
                            const float tx = xs - ix;
                            const float ty = ys - iy;
                            const Color* p = in.data() + static_cast<size_t>(iy) * size + ix;
                            for (int i = 0; i < 3; ++i)
                            {
                                out[static_cast<size_t>(y) * size + x][i] =
                                    (1.F - ty) * ((1.F - tx) * p[0][i] + tx * p[1][i]) +
                                    ty * ((1.F - tx) * p[size][i] + tx * p[size + 1][i]);
                            }
                        }
                    }
                }
                return out;
            }

            //! Scale the rows of an image, and transpose it.
            std::vector<Color> scaleRows(
                const std::vector<Color>& in,
                int w,
                int h,
                int outW,
                int threads)
            {
                const auto lanczos = [](float x)
                {
                    const float a = static_cast<float>(x * pi);
                    return a > 1e-6F ?
                        (std::sin(a / 3.F) * std::sin(a) / (a / 3.F * a)) :
                        1.F;
                };
                std::vector<Color> out(static_cast<size_t>(outW) * h, Color{});
                parallelFor(outW, threads, [&](int x0, int x1)
                    {
                        for (int x = x0; x < x1; ++x)
                        {
                            // The kernel is not widened to scale down: that is
                            // what is wanted here, not a mistake to correct.
                            const float center = (x + .5F) * (w / static_cast<float>(outW));
                            const int i = static_cast<int>(std::floor(center));
                            const int j0 = std::max(0, i - 2);
                            const int j1 = std::min(w - 1, i + 3);
                            float weights[6];
                            float sum = 0.F;
                            for (int j = j0; j <= j1; ++j)
                            {
                                const float d = std::abs(j - center);
                                weights[j - j0] = d <= 3.F ? lanczos(d) : 0.F;
                                sum += weights[j - j0];
                            }
                            for (int y = 0; y < h; ++y)
                            {
                                Color& p = out[static_cast<size_t>(x) * h + y];
                                for (int j = j0; j <= j1; ++j)
                                {
                                    const float k = weights[j - j0] / sum;
                                    const Color& q = in[static_cast<size_t>(y) * w + j];
                                    for (int c = 0; c < 3; ++c)
                                    {
                                        p[c] += k * q[c];
                                    }
                                }
                            }
                        }
                    });
                return out;
            }

            struct Kernel
            {
                Planes planes;
                int w = 0;
                int h = 0;
                //! The pixel that lands on the one it is the effect of.
                int x = 0;
                int y = 0;
            };

            Kernel getKernel(const Bloom& bloom, int w, int h, int threads)
            {
                const float total = bloom.bloom + bloom.glare;
                const float mix = total > 1e-6F ? (bloom.bloom / total) : 0.F;
                std::vector<float> grid(static_cast<size_t>(gridSize) * gridSize, 0.F);
                const bool glare = std::abs(mix - 1.F) > 1e-4F;
                if (glare)
                {
                    addGlare(grid, bloom, 1.F - mix);
                }
                if (mix > 1e-4F)
                {
                    addGaussians(grid, mix);
                }
                for (int y = 0; y < gridSize; ++y)
                {
                    for (int x = 0; x < gridSize; ++x)
                    {
                        const int dx = x - 256;
                        const int dy = y - 256;
                        if (dy * dy + dx * dx > 256 * 256)
                        {
                            grid[static_cast<size_t>(y) * gridSize + x] = 0.F;
                        }
                    }
                }

                int size = 0;
                std::vector<Color> image = getSpectrum(grid, bloom.colorShift, size, threads);
                blur(image, size, 4);
                const float rotation = bloom.rotation +
                    (glare ? (180.F / (bloom.streaks * 2)) : 0.F);
                if (std::abs(rotation) > 1e-5F)
                {
                    image = rotate(image, size, rotation);
                }

                Kernel out;
                const float diagonal = std::sqrt(
                    static_cast<float>(h) * h + static_cast<float>(w) * w);
                out.w = std::max(1, static_cast<int>(diagonal * .01F * bloom.size) & ~1);
                out.h = std::max(1, static_cast<int>(
                    out.w / static_cast<float>(size & ~1) * size));
                image = scaleRows(image, size, size, out.w, threads);
                image = scaleRows(image, size, out.w, out.h, threads);

                const float saturation = bloom.colorIntensity * 2.F;
                double sums[3] = { 0.0, 0.0, 0.0 };
                for (auto& i : image)
                {
                    for (auto& j : i)
                    {
                        j = std::clamp(j, 0.F, 5.F);
                    }
                    const float mean = (i[0] + i[1] + i[2]) / 3.F;
                    for (int c = 0; c < 3; ++c)
                    {
                        i[c] = (1.F - saturation) * mean + i[c] * saturation;
                        sums[c] += i[c];
                    }
                }
                // Green and blue are made as strong as red, so that white
                // stays white, and the whole is given the strength asked for.
                double gains[3] = { 1.0, 1.0, 1.0 };
                double sum = 0.0;
                for (int c = 0; c < 3; ++c)
                {
                    if (sums[c] > 1e-8)
                    {
                        gains[c] = sums[0] / sums[c];
                    }
                    sum += sums[c] * gains[c] / 3.0;
                }
                const double strength = sum > 0.0 ? (.2 * total / sum) : 0.0;
                for (int c = 0; c < 3; ++c)
                {
                    out.planes[c].resize(image.size());
                    const float scale = static_cast<float>(gains[c] * strength);
                    for (int y = 0; y < out.h; ++y)
                    {
                        const size_t i = static_cast<size_t>(y) * out.w;
                        for (int x = 0; x < out.w; ++x)
                        {
                            // Mirrored, as the renderer has it.
                            out.planes[c][i + x] = image[i + (out.w - 1 - x)][c] * scale;
                        }
                    }
                }
                out.x = out.w / 2;
                out.y = std::max(0, out.h - 1 - out.w / 2);
                return out;
            }

            // ---- Convolution

            //! A kernel ready to be used: transformed, at a size that leaves
            //! room for blocks of the image.
            struct Spectrum
            {
                explicit Spectrum(int size) : fft(size), size(size) {}

                FFT fft;
                int size = 0;
                int block = 0;
                int w = 0;
                int h = 0;
                int x = 0;
                int y = 0;
                std::array<Complex, 3> planes;
            };

            std::shared_ptr<Spectrum> createSpectrum(const Bloom& bloom, int w, int h, int threads)
            {
                const Kernel kernel = getKernel(bloom, w, h, threads);
                const int max = std::max(kernel.w, kernel.h);
                int size = 512;
                while (size < max * 2)
                {
                    size *= 2;
                }
                auto out = std::make_shared<Spectrum>(size);
                out->block = size - max + 1;
                out->w = kernel.w;
                out->h = kernel.h;
                out->x = kernel.x;
                out->y = kernel.y;
                for (int c = 0; c < 3; ++c)
                {
                    Complex data(static_cast<size_t>(size) * size);
                    for (int y = 0; y < kernel.h; ++y)
                    {
                        std::copy_n(
                            kernel.planes[c].data() + static_cast<size_t>(y) * kernel.w,
                            kernel.w,
                            data.re.data() + static_cast<size_t>(y) * size);
                    }
                    out->fft.transform(data, false, threads);
                    out->planes[c] = std::move(data);
                }
                return out;
            }

            //! The frames of a sequence share a kernel, which takes longer to
            //! make than to use.
            std::shared_ptr<Spectrum> getSpectrum(const Bloom& bloom, int w, int h, int threads)
            {
                struct Item
                {
                    Bloom bloom;
                    int w = 0;
                    int h = 0;
                    std::shared_ptr<Spectrum> spectrum;
                };
                static std::mutex mutex;
                static std::list<Item> cache;
                std::unique_lock<std::mutex> lock(mutex);
                for (auto i = cache.begin(); i != cache.end(); ++i)
                {
                    if (i->w == w && i->h == h && i->bloom == bloom)
                    {
                        cache.splice(cache.begin(), cache, i);
                        return cache.front().spectrum;
                    }
                }
                cache.push_front({ bloom, w, h, createSpectrum(bloom, w, h, threads) });
                if (cache.size() > 2)
                {
                    cache.pop_back();
                }
                return cache.front().spectrum;
            }

            //! Multiply the transform of two real images, one in the real part
            //! and one in the imaginary part, each by a kernel of its own.
            void multiply(Complex& data, const Complex& a, const Complex& b, int size)
            {
                const size_t mask = size - 1;
                for (size_t y = 0; y <= static_cast<size_t>(size) / 2; ++y)
                {
                    const size_t y2 = (size - y) & mask;
                    for (size_t x = 0; x < static_cast<size_t>(size); ++x)
                    {
                        const size_t i = y * size + x;
                        const size_t j = y2 * size + ((size - x) & mask);
                        if (y == y2 && j < i)
                        {
                            continue;
                        }
                        // The images' own transforms, from what the two
                        // opposite frequencies have in common and what not.
                        const float ar = (data.re[i] + data.re[j]) * .5F;
                        const float ai = (data.im[i] - data.im[j]) * .5F;
                        const float br = (data.im[i] + data.im[j]) * .5F;
                        const float bi = (data.re[j] - data.re[i]) * .5F;
                        const float cr = ar * a.re[i] - ai * a.im[i];
                        const float ci = ar * a.im[i] + ai * a.re[i];
                        const float dr = br * b.re[i] - bi * b.im[i];
                        const float di = br * b.im[i] + bi * b.re[i];
                        data.re[i] = cr - di;
                        data.im[i] = ci + dr;
                        data.re[j] = cr + di;
                        data.im[j] = dr - ci;
                    }
                }
            }
        }

        void addBloom(
            Planes& planes,
            int w,
            int h,
            const Bloom& bloom,
            float threshold,
            int threads)
        {
            // What is not a finite number would spread over everything.
            const auto bright = [threshold](float v)
            {
                return std::isfinite(v) ? std::max(0.F, v - threshold) : 0.F;
            };
            bool any = false;
            for (const auto& plane : planes)
            {
                any |= std::any_of(plane.begin(), plane.end(), [&](float v)
                    {
                        return bright(v) > 0.F;
                    });
            }
            if (!any)
            {
                return;
            }

            const auto spectrum = getSpectrum(bloom, w, h, threads);
            const int size = spectrum->size;
            const int block = spectrum->block;
            const float scale = 1.F / (static_cast<float>(size) * size);
            Planes effect;
            for (auto& i : effect)
            {
                i.resize(planes[0].size(), 0.F);
            }
            std::vector<std::pair<int, int> > blocks;
            for (int y = 0; y < h; y += block)
            {
                for (int x = 0; x < w; x += block)
                {
                    blocks.push_back({ x, y });
                }
            }
            std::mutex mutex;
            parallelFor(static_cast<int>(blocks.size()), threads, [&](int i0, int i1)
                {
                    for (int i = i0; i < i1; ++i)
                    {
                        const int x0 = blocks[i].first;
                        const int y0 = blocks[i].second;
                        const int bw = std::min(block, w - x0);
                        const int bh = std::min(block, h - y0);
                        // Red and green together, and then blue.
                        for (int c = 0; c < 3; c += 2)
                        {
                            const int channels = std::min(2, 3 - c);
                            Complex data(static_cast<size_t>(size) * size);
                            bool used = false;
                            for (int j = 0; j < channels; ++j)
                            {
                                auto& part = 0 == j ? data.re : data.im;
                                for (int y = 0; y < bh; ++y)
                                {
                                    const float* p = planes[c + j].data() +
                                        static_cast<size_t>(y0 + y) * w + x0;
                                    float* q = part.data() + static_cast<size_t>(y) * size;
                                    for (int x = 0; x < bw; ++x)
                                    {
                                        q[x] = bright(p[x]);
                                        used |= q[x] > 0.F;
                                    }
                                }
                            }
                            if (!used)
                            {
                                continue;
                            }
                            spectrum->fft.transform(data, false, 1);
                            multiply(
                                data,
                                spectrum->planes[c],
                                spectrum->planes[std::min(c + 1, 2)],
                                size);
                            spectrum->fft.transform(data, true, 1);

                            const int left = x0 - spectrum->x;
                            const int top = y0 - spectrum->y;
                            const int xMin = std::max(0, left);
                            const int xMax = std::min(w, left + bw + spectrum->w - 1);
                            const int yMin = std::max(0, top);
                            const int yMax = std::min(h, top + bh + spectrum->h - 1);
                            std::unique_lock<std::mutex> lock(mutex);
                            for (int j = 0; j < channels; ++j)
                            {
                                const auto& part = 0 == j ? data.re : data.im;
                                for (int y = yMin; y < yMax; ++y)
                                {
                                    const float* p = part.data() +
                                        static_cast<size_t>(y - top) * size - left;
                                    float* q = effect[c + j].data() + static_cast<size_t>(y) * w;
                                    for (int x = xMin; x < xMax; ++x)
                                    {
                                        q[x] += p[x] * scale;
                                    }
                                }
                            }
                        }
                    }
                });
            for (int c = 0; c < 3; ++c)
            {
                for (size_t i = 0; i < planes[c].size(); ++i)
                {
                    planes[c][i] += effect[c][i];
                }
            }
        }
    }
}
