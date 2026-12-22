// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#pragma once

#include <ImfHeader.h>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tl
{
    //! Corona render files.
    //!
    //! A CXR is an OpenEXR file that holds the render as it was before the
    //! frame buffer's post processing, with the post processing's settings in
    //! the header. This applies them, which gives the picture the frame buffer
    //! shows, as linear light in Rec.709 primaries.
    namespace cxr
    {
        //! Red, green, and blue, each a plane of its own.
        typedef std::array<std::vector<float>, 3> Planes;

        //! Color mapping operators.
        enum class Operator
        {
            SimpleExposure,
            PhotographicExposure,
            LinearToSrgb,
            WhiteBalanceImproved,
            WhiteBalance,
            GreenMagentaTint,
            Tint,
            Contrast,
            Saturation,
            AcesOt
        };

        //! A step of the color mapping, with what its operator needs worked
        //! out beforehand.
        struct Step
        {
            Operator op = Operator::SimpleExposure;
            //! A gain, an exponent, or an amount.
            float value = 0.F;
            //! The gain of the photographic exposure with the default camera,
            //! which the bloom threshold is measured with.
            float defaultGain = 1.F;
            //! A gain or an exponent for each channel.
            std::array<float, 3> rgb = { 1.F, 1.F, 1.F };
            std::array<std::array<float, 3>, 3> matrix = {};
        };

        //! Bloom and glare settings.
        struct Bloom
        {
            float bloom = 1.F;
            float glare = 1.F;
            float threshold = 1.F;
            int streaks = 3;
            float rotation = 15.F;
            float colorShift = .5F;
            float colorIntensity = .3F;
            float streakBlur = .2F;
            //! Percentage of the image's diagonal.
            float size = 15.F;

            bool operator == (const Bloom&) const = default;
        };

        //! The frame buffer's settings.
        struct Settings
        {
            bool denoise = false;
            float denoiseAmount = 1.F;
            std::optional<Bloom> bloom;
            std::vector<Step> steps;
            float gamma = 2.2F;
            float blurRadius = 0.F;
            float sharpenAmount = 0.F;
            float sharpenRadius = 0.F;
            float chromaticAberration = 0.F;
            //! What the header asks for and is left out.
            std::vector<std::string> notApplied;
        };

        //! Get the settings from a header.
        Settings getSettings(const Imf::Header&);

        //! Get the color mapping's steps, in the order they are applied, from
        //! the base 64 text of the pipeline attribute. "iso", "fStop", and
        //! "shutter" are the camera's.
        std::vector<Step> getSteps(
            const std::string&,
            float iso,
            float fStop,
            float shutter,
            std::vector<std::string>& notApplied);

        //! Apply the settings, except for the denoising, to an image.
        void process(Planes&, int w, int h, const Settings&, int threads);

        //! Apply the color mapping to a run of pixels.
        void colorMap(
            const std::vector<Step>&,
            float* r,
            float* g,
            float* b,
            size_t);

        //! Add the bloom and glare of what is brighter than the threshold.
        void addBloom(Planes&, int w, int h, const Bloom&, float threshold, int threads);

        //! Divide a count among threads. The function is given the first and
        //! one past the last of its share.
        void parallelFor(int count, int threads, const std::function<void(int, int)>&);

        //! CIE 1931 2 degree color matching functions, from 360 to 830
        //! nanometers in steps of 5.
        extern const std::array<std::array<double, 3>, 95> cie1931;
    }
}
