// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/IO/CXRPrivate.h>
#include <tlRender/IO/EXRPrivate.h>
#include <tlRender/IO/ReadCancel.h>

#include <ftk/Core/Format.h>
#include <ftk/Core/LogSystem.h>
#include <ftk/Core/Memory.h>
#include <ftk/Core/Path.h>
#include <ftk/Core/String.h>

#include <ImfChannelList.h>
#include <ImfFrameBuffer.h>
#include <ImfInputPart.h>
#include <ImfMultiPartInputFile.h>
#include <ImfStringAttribute.h>
#include <ImfThreading.h>

#include <half.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace tl
{
    namespace exr
    {
        struct IStream::Private
        {
            std::shared_ptr<ftk::FileIO> f;
            const uint8_t* p = nullptr;
            uint64_t size = 0;
            uint64_t pos = 0;
        };

        IStream::IStream(const std::string& fileName) :
            Imf::IStream(fileName.c_str()),
            _p(new Private)
        {
            FTK_P();
            p.f = ftk::FileIO::create(fileName, ftk::FileMode::Read);
            p.p = p.f->getMemP();
            p.size = p.f->getSize();
        }

        IStream::IStream(const std::string& fileName, const uint8_t* memP, size_t memSize) :
            Imf::IStream(fileName.c_str()),
            _p(new Private)
        {
            FTK_P();
            p.p = memP;
            p.size = memSize;
        }

        IStream::~IStream()
        {}

        bool IStream::isMemoryMapped() const
        {
            return _p->p;
        }

        char* IStream::readMemoryMapped(int n)
        {
            FTK_P();
            if (p.pos >= p.size || (p.pos + n) > p.size)
            {
                throw std::runtime_error(ftk::Format("Error reading file: \"{0}\"").arg(fileName()));
            }
            char* out = nullptr;
            if (p.p)
            {
                out = const_cast<char*>(reinterpret_cast<const char*>(p.p)) + p.pos;
                p.pos += n;
            }
            return out;
        }

        bool IStream::read(char c[], int n)
        {
            FTK_P();
            if (p.pos >= p.size || (p.pos + n) > p.size)
            {
                throw std::runtime_error(ftk::Format("Error reading file: \"{0}\"").arg(fileName()));
            }
            if (p.p)
            {
                std::memcpy(c, p.p + p.pos, n);
            }
            else
            {
                p.f->read(c, n);
            }
            p.pos += n;
            return p.pos < p.size;
        }

        uint64_t IStream::tellg()
        {
            return _p->pos;
        }

        void IStream::seekg(uint64_t pos)
        {
            FTK_P();
            if (p.f)
            {
                p.f->seek(pos, ftk::SeekMode::Set);
            }
            p.pos = pos;
        }

        namespace
        {
            [[maybe_unused]] std::string getLabel(Imf::PixelType value)
            {
                const std::array<std::string, 3> data =
                {
                    "UInt",
                    "Half",
                    "Float"
                };
                return data[value];
            }

            [[maybe_unused]] std::string getLabel(Imf::Compression value)
            {
                static const std::array<std::string, static_cast<size_t>(Imf::Compression::NUM_COMPRESSION_METHODS) > data =
                {
                    "None",
                    "RLE",
                    "ZIPS",
                    "ZIP",
                    "PIZ",
                    "PXR24",
                    "B44",
                    "B44A",
                    "DWAA",
                    "DWAB",
#if TLRENDER_OPENEXR_VERSION >= 30400
                    // Two of them: HTJ2K in blocks of 256 scan lines and in
                    // blocks of 32. Named as OpenEXR names them, and new in
                    // 3.4, so a build against an older library has no
                    // entries for them.
                    "HTJ2K256",
                    "HTJ2K32"
#endif // TLRENDER_OPENEXR_VERSION
                };
                return data[value];
            }

            //! Say what the color of a Corona image is, which its header only
            //! does in Corona's own way: linear Rec.709, and with the frame
            //! buffer's tone mapping applied.
            void coronaTags(const Imf::Header& header, bool cxr, ftk::ImageTags& tags)
            {
                const auto* colorSpace =
                    header.findTypedAttribute<Imf::StringAttribute>("corona.colorspace");
                const bool declared =
                    tags.count("Chromaticities") || tags.count("colorInteropID");
                if (cxr ||
                    (!declared && colorSpace && "srgb" == colorSpace->value()))
                {
                    tags["Tone Mapped"] = "Corona";
                    if (!declared)
                    {
                        tags["Chromaticities"] = ".64 .33 .3 .6 .15 .06 .3127 .329";
                    }
                }
            }

            bool isCXR(const std::string& fileName)
            {
                return ".cxr" == ftk::toLower(ftk::Path(fileName).getExt());
            }

            //! What a read that is no longer wanted ends with.
            struct Cancelled : public std::runtime_error
            {
                Cancelled() : std::runtime_error("Cancelled") {}
            };

            void checkCancelled()
            {
                if (ReadCancel::isCancelled())
                {
                    throw Cancelled();
                }
            }

            //! Lets a number of threads in at a time, in the order they came,
            //! which is the order the frames are wanted in.
            class Gate
            {
            public:
                explicit Gate(int count) :
                    _free(count)
                {}

                void enter()
                {
                    std::unique_lock<std::mutex> lock(_mutex);
                    const auto i = _waiting.insert(_waiting.end(), 0);
                    while (_free <= 0 || i != _waiting.begin())
                    {
                        if (ReadCancel::isCancelled())
                        {
                            _waiting.erase(i);
                            _cv.notify_all();
                            throw Cancelled();
                        }
                        _cv.wait_for(lock, std::chrono::milliseconds(20));
                    }
                    _waiting.erase(i);
                    --_free;
                    _cv.notify_all();
                }

                void leave()
                {
                    {
                        std::unique_lock<std::mutex> lock(_mutex);
                        ++_free;
                    }
                    _cv.notify_all();
                }

            private:
                int _free = 0;
                std::list<int> _waiting;
                std::condition_variable _cv;
                std::mutex _mutex;
            };

            //! A CXR file read into memory in one go.
            //!
            //! A CXR holds a hundred channels or more, which are compressed
            //! together, so any picture from it needs all of its hundreds of
            //! megabytes. The frames of a sequence are asked for together, and
            //! reading them all at the same time makes the first one as late
            //! as the last. A few at a time, they arrive one after another in
            //! the same time overall. How many are held in memory while they
            //! are decoded is limited as well.
            //!
            //! Thumbnails have a turn of their own, so that neither waits for
            //! all of the other, and a frame that is waited for has none.
            class MemoryFile
            {
            public:
                enum class Use
                {
                    Frame,
                    Thumbnail,
                    Waited
                };

                MemoryFile(const std::string& fileName, Use use)
                {
                    static Gate frames(8);
                    static Gate thumbnails(1);
                    static Gate reads(2);
                    switch (use)
                    {
                    case Use::Frame: _turn.take(frames); break;
                    case Use::Thumbnail: _turn.take(thumbnails); break;
                    default: break;
                    }
                    Turn readTurn;
                    if (Use::Frame == use)
                    {
                        readTurn.take(reads);
                    }
                    auto f = ftk::FileIO::create(
                        fileName, ftk::FileMode::Read, ftk::FileRead::Normal);
                    _mem.size = f->getSize();
                    _data = std::make_unique_for_overwrite<uint8_t[]>(_mem.size);
                    // In pieces, so that closing the file does not wait for
                    // the whole of it.
                    const size_t piece = 32 * ftk::megabyte;
                    for (size_t i = 0; i < _mem.size; i += piece)
                    {
                        checkCancelled();
                        f->read(_data.get() + i, std::min(piece, _mem.size - i));
                    }
                    _mem.p = _data.get();
                }

                const ftk::MemFile& getMem() const
                {
                    return _mem;
                }

            private:
                struct Turn
                {
                    Turn() = default;
                    Turn(const Turn&) = delete;
                    Turn& operator = (const Turn&) = delete;

                    ~Turn()
                    {
                        if (p)
                        {
                            p->leave();
                        }
                    }

                    void take(Gate& value)
                    {
                        value.enter();
                        p = &value;
                    }

                    Gate* p = nullptr;
                };

                // Ends after the memory is freed.
                Turn _turn;
                std::unique_ptr<uint8_t[]> _data;
                ftk::MemFile _mem;
            };

            class File
            {
            public:
                //! "numThreads" is how many of OpenEXR's threads may decode
                //! the file, or zero for the calling thread alone.
                File(
                    const std::string& fileName,
                    const ftk::MemFile* mem,
                    int numThreads = 0) :
                    _numThreads(numThreads)
                {
                    // Open the file.
                    if (mem)
                    {
                        _s.reset(new IStream(fileName, mem->p, mem->size));
                    }
                    else
                    {
                        _s.reset(new IStream(fileName));
                    }
                    _f.reset(new Imf::MultiPartInputFile(*_s, numThreads));

                    // Get the tags: the first part's, and what the others
                    // have of their own.
                    const int partsCount = _f->parts();
                    if (partsCount > 0)
                    {
                        readTags(_f->header(0), _info.tags);
                    }
                    if (partsCount > 1)
                    {
                        std::vector<const Imf::Header*> headers;
                        for (int part = 0; part < partsCount; ++part)
                        {
                            headers.push_back(&_f->header(part));
                        }
                        readPartTags(headers, _info.tags);
                    }

                    // Only a file that is named one is a CXR: an EXR that was
                    // made from one can have all of its attributes, and what
                    // they ask for has been done to it already.
                    const bool cxr = 1 == partsCount && isCXR(fileName);
                    if (partsCount > 0)
                    {
                        coronaTags(_f->header(0), cxr, _info.tags);
                    }
                    if (cxr)
                    {
                        _addBeauty();
                    }

                    // Get the layers.
                    for (int part = 0; part < partsCount; ++part)
                    {
                        std::string view;
                        const Imf::Header& imfHeader = _f->header(part);
                        if (_f->header(part).hasView())
                        {
                            view = imfHeader.view();
                            if (!view.empty() && view[0] != '.')
                            {
                                view.insert(view.begin(), '.');
                            }
                        }

                        const ftk::Box2I displayWindow = fromImath(imfHeader.displayWindow());
                        const ftk::Box2I infoDataWindow =
                            fromImath(imfHeader.dataWindow());
                        const auto& imfChannels = imfHeader.channels();
                        std::set<std::string> imfChannelNames;
                        for (auto i = imfChannels.begin(); i != imfChannels.end(); ++i)
                        {
                            imfChannelNames.insert(i.name());
                        }
                        std::set<std::string> imfDefaultChannelNames = getDefaultChannels(imfChannelNames);

                        // Add RGB and RGBA layers.
                        auto r = imfDefaultChannelNames.find("r");
                        if (r == imfDefaultChannelNames.end())
                        {
                            r = imfDefaultChannelNames.find("R");
                        }
                        auto g = imfDefaultChannelNames.find("g");
                        if (g == imfDefaultChannelNames.end())
                        {
                            g = imfDefaultChannelNames.find("G");
                        }
                        auto b = imfDefaultChannelNames.find("b");
                        if (b == imfDefaultChannelNames.end())
                        {
                            b = imfDefaultChannelNames.find("B");
                        }
                        auto a = imfDefaultChannelNames.find("a");
                        if (a == imfDefaultChannelNames.end())
                        {
                            a = imfDefaultChannelNames.find("A");
                        }
                        if (r != imfDefaultChannelNames.end() &&
                            g != imfDefaultChannelNames.end() &&
                            b != imfDefaultChannelNames.end() &&
                            a != imfDefaultChannelNames.end())
                        {
                            const Imf::PixelType imfPixelType = imfChannels[*r].type;
                            if (imfPixelType == imfChannels[*g].type &&
                                imfPixelType == imfChannels[*b].type &&
                                imfPixelType == imfChannels[*a].type &&
                                1 == imfChannels[*r].xSampling &&
                                1 == imfChannels[*r].ySampling &&
                                1 == imfChannels[*g].xSampling &&
                                1 == imfChannels[*g].ySampling &&
                                1 == imfChannels[*b].xSampling &&
                                1 == imfChannels[*b].ySampling &&
                                1 == imfChannels[*a].xSampling &&
                                1 == imfChannels[*a].ySampling)
                            {
                                ftk::ImageInfo info;
                                info.name = "RGBA" + view;
                                info.size.w = displayWindow.w();
                                info.size.h = displayWindow.h();
                                info.pixelAspectRatio = imfHeader.pixelAspectRatio();
                                info.layout.mirror.y = true;
                                switch (imfPixelType)
                                {
                                case Imf::PixelType::HALF:  info.type = ftk::ImageType::RGBA_F16; break;
                                case Imf::PixelType::FLOAT: info.type = ftk::ImageType::RGBA_F32; break;
                                case Imf::PixelType::UINT:  info.type = ftk::ImageType::RGBA_U32; break;
                                default: break;
                                }
                                if (info.type != ftk::ImageType::None)
                                {
                                    _info.video.push_back(info);
                                    Layer layer;
                                    layer.part = part;
                                    layer.channels.push_back(*r);
                                    layer.channels.push_back(*g);
                                    layer.channels.push_back(*b);
                                    layer.channels.push_back(*a);
                                    layer.pixelType = imfPixelType;
                                    _layers.push_back(layer);
                                    imfDefaultChannelNames.erase(r);
                                    imfDefaultChannelNames.erase(g);
                                    imfDefaultChannelNames.erase(b);
                                    imfDefaultChannelNames.erase(a);
                                }
                            }
                        }
                        else if (r != imfDefaultChannelNames.end() &&
                            g != imfDefaultChannelNames.end() &&
                            b != imfDefaultChannelNames.end())
                        {
                            const Imf::PixelType imfPixelType = imfChannels[*r].type;
                            if (imfPixelType == imfChannels[*g].type &&
                                imfPixelType == imfChannels[*b].type &&
                                1 == imfChannels[*r].xSampling &&
                                1 == imfChannels[*r].ySampling &&
                                1 == imfChannels[*g].xSampling &&
                                1 == imfChannels[*g].ySampling &&
                                1 == imfChannels[*b].xSampling &&
                                1 == imfChannels[*b].ySampling)
                            {
                                ftk::ImageInfo info;
                                switch (imfPixelType)
                                {
                                case Imf::PixelType::HALF:  info.type = ftk::ImageType::RGB_F16; break;
                                case Imf::PixelType::FLOAT: info.type = ftk::ImageType::RGB_F32; break;
                                case Imf::PixelType::UINT:  info.type = ftk::ImageType::RGB_U32; break;
                                default: break;
                                }
                                const bool planar = _usePlanes(
                                    info, displayWindow == infoDataWindow);
                                if (info.type != ftk::ImageType::None)
                                {
                                    info.name = "RGB" + view;
                                    info.size.w = displayWindow.w();
                                    info.size.h = displayWindow.h();
                                    info.pixelAspectRatio = imfHeader.pixelAspectRatio();
                                    info.layout.mirror.y = true;
                                    _info.video.push_back(info);
                                    Layer layer;
                                    layer.part = part;
                                    layer.channels.push_back(*r);
                                    layer.channels.push_back(*g);
                                    layer.channels.push_back(*b);
                                    layer.pixelType = imfPixelType;
                                    layer.planar = planar;
                                    _layers.push_back(layer);
                                    imfDefaultChannelNames.erase(r);
                                    imfDefaultChannelNames.erase(g);
                                    imfDefaultChannelNames.erase(b);
                                }
                            }
                        }

                        // Add remaining default layers.
                        for (const auto& imfChannelName : imfDefaultChannelNames)
                        {
                            ftk::ImageInfo info;
                            const Imf::PixelType imfPixelType = imfChannels[imfChannelName].type;
                            switch (imfPixelType)
                            {
                            case Imf::PixelType::HALF:  info.type = ftk::ImageType::L_F16; break;
                            case Imf::PixelType::FLOAT: info.type = ftk::ImageType::L_F32; break;
                            case Imf::PixelType::UINT:  info.type = ftk::ImageType::L_U32; break;
                            default: break;
                            }
                            if (info.type != ftk::ImageType::None &&
                                1 == imfChannels[imfChannelName].xSampling &&
                                1 == imfChannels[imfChannelName].ySampling)
                            {
                                info.name = imfChannelName + view;
                                info.size.w = displayWindow.w();
                                info.size.h = displayWindow.h();
                                info.pixelAspectRatio = imfHeader.pixelAspectRatio();
                                info.layout.mirror.y = true;
                                _info.video.push_back(info);
                                Layer layer;
                                layer.part = part;
                                layer.channels.push_back(imfChannelName);
                                layer.pixelType = imfPixelType;
                                _layers.push_back(layer);
                            }
                        }

                        // Add OpenEXR layers.
                        std::set<std::string> imfLayerNames;
                        imfChannels.layers(imfLayerNames);
                        for (const auto& i : imfLayerNames)
                        {
                            std::vector<std::string> imfHalfNames;
                            std::vector<std::string> imfFloatNames;
                            std::vector<std::string> imfUIntNames;
                            Imf::ChannelList::ConstIterator j0;
                            Imf::ChannelList::ConstIterator j1;
                            imfChannels.channelsInLayer(i, j0, j1);
                            for (auto j = j0; j != j1; ++j)
                            {
                                if (1 == j.channel().xSampling &&
                                    1 == j.channel().ySampling)
                                {
                                    switch (j.channel().type)
                                    {
                                    case Imf::PixelType::HALF:  imfHalfNames.push_back(j.name());  break;
                                    case Imf::PixelType::FLOAT: imfFloatNames.push_back(j.name()); break;
                                    case Imf::PixelType::UINT:  imfUIntNames.push_back(j.name());  break;
                                    default: break;
                                    }
                                }
                            }
                            ftk::ImageInfo info;
                            Layer layer;
                            if (imfHalfNames.size() > 0 && imfHalfNames.size() <= 4)
                            {
                                info.type = getFloatImageType(imfHalfNames.size(), 16);
                                reorderChannels(imfHalfNames);
                                layer.channels.insert(layer.channels.end(), imfHalfNames.begin(), imfHalfNames.end());
                                layer.pixelType = Imf::PixelType::HALF;
                            }
                            else if (imfFloatNames.size() > 0 && imfFloatNames.size() <= 4)
                            {
                                info.type = getFloatImageType(imfFloatNames.size(), 32);
                                reorderChannels(imfFloatNames);
                                layer.channels.insert(layer.channels.end(), imfFloatNames.begin(), imfFloatNames.end());
                                layer.pixelType = Imf::PixelType::FLOAT;
                            }
                            else if (imfUIntNames.size() > 0 && imfUIntNames.size() <= 4)
                            {
                                info.type = getIntImageType(imfUIntNames.size(), 16);
                                reorderChannels(imfUIntNames);
                                layer.channels.insert(layer.channels.end(), imfUIntNames.begin(), imfUIntNames.end());
                                layer.pixelType = Imf::PixelType::UINT;
                            }
                            layer.planar = _usePlanes(
                                info, displayWindow == infoDataWindow);
                            if (info.type != ftk::ImageType::None)
                            {
                                info.name = i + view;
                                info.size.w = displayWindow.w();
                                info.size.h = displayWindow.h();
                                info.pixelAspectRatio = imfHeader.pixelAspectRatio();
                                info.layout.mirror.y = true;
                                _info.video.push_back(info);
                                layer.part = part;
                                _layers.push_back(layer);
                            }
                        }
                    }
                    if (_info.video.empty())
                    {
                        throw std::runtime_error(ftk::Format("Unsupported image type: \"{0}\"").arg(fileName));
                    }
                }

                const IOInfo& getInfo() const
                {
                    return _info;
                }

                VideoData read(
                    const std::string& fileName,
                    const OTIO_NS::RationalTime& time,
                    const IOOptions& options)
                {
                    VideoData out;
                    int layer = 0;
                    if (const auto i = options.find("Layer");
                        i != options.end())
                    {
                        layer = std::min(
                            std::atoi(i->second.c_str()),
                            static_cast<int>(_info.video.size()) - 1);
                    }
                    if (layer >= 0 && layer < static_cast<int>(_info.video.size()) && layer < static_cast<int>(_layers.size()))
                    {
                        Imf::InputPart imfPart(*_f, _layers[layer].part);
                        if (_layers[layer].beauty)
                        {
                            out.image = _readBeauty(imfPart);
                            return out;
                        }
                        const Imf::Header& imfHeader = _f->header(_layers[layer].part);
                        const ftk::Box2I displayWindow = fromImath(imfHeader.displayWindow());
                        const ftk::Box2I dataWindow = fromImath(imfHeader.dataWindow());
                        const ftk::Box2I intersectedWindow = ftk::intersect(displayWindow, dataWindow);
                        const bool fast = displayWindow == dataWindow;

                        // The type was chosen from the first file of the
                        // sequence. A later frame can have a data window the
                        // first did not, and the windowed read below writes
                        // interleaved pixels: read that frame interleaved
                        // rather than write those pixels into planes. The
                        // renderer draws from the image's own info, so a frame
                        // that differs from the rest still draws.
                        ftk::ImageInfo imageInfo = _info.video[layer];
                        if (!fast && ftk::ImageType::RGB_F16_P == imageInfo.type)
                        {
                            imageInfo.type = ftk::ImageType::RGB_F16;
                        }
                        out.image = ftk::Image::create(imageInfo);
                        // The frame's own tags, and in a file of more than
                        // one part, which part the layer is read from: its
                        // header tags are the ones prefixed "Part N/".
                        ftk::ImageTags tags = _info.tags;
                        if (_f->parts() > 1)
                        {
                            tags["Part"] = ftk::Format("{0}").arg(_layers[layer].part);
                        }
                        out.image->setTags(tags);

                        // Leaving lines out saves decoding only where each
                        // line is a compressed block of its own. A frame that
                        // is waited for is read whole.
                        int lineStep = 1;
                        const Imf::Compression compression = imfHeader.compression();
                        if (const auto i = options.find("SeqIO/LineStep");
                            i != options.end() &&
                            !options.count("SeqIO/Parallel") &&
                            !imfHeader.hasTileDescription() &&
                            (Imf::NO_COMPRESSION == compression ||
                                Imf::RLE_COMPRESSION == compression ||
                                Imf::ZIPS_COMPRESSION == compression))
                        {
                            lineStep = std::clamp(std::atoi(i->second.c_str()), 1, 16);
                        }

                        const int channels = ftk::getChannelCount(imageInfo.type);
                        const int channelByteCount = ftk::getBitDepth(imageInfo.type) / 8;
                        const int cb = channels * channelByteCount;
                        const int scb = imageInfo.size.w * channels * channelByteCount;
                        if (fast)
                        {
                            // Where a channel's samples sit. Interleaved, they
                            // are one pixel apart and the channel starts at its
                            // offset within the first pixel; planar, they are
                            // one sample apart and the channel starts at its
                            // own plane.
                            const bool planar =
                                ftk::ImageType::RGB_F16_P == imageInfo.type;
                            const int xStride = planar ? channelByteCount : cb;
                            const int yStride = planar ?
                                (imageInfo.size.w * channelByteCount) : scb;
                            const size_t planeByteCount =
                                static_cast<size_t>(imageInfo.size.w) *
                                imageInfo.size.h * channelByteCount;
                            Imf::FrameBuffer frameBuffer;
                            for (int c = 0; c < channels; ++c)
                            {
                                const ftk::V2I sampling(1, 1);
                                // OpenEXR addresses pixels in absolute coordinates,
                                // so the slice base must be biased by the window
                                // origin (as the non-fast path does for the data
                                // window). Without this, a non-zero display-window
                                // origin shifts the image and writes past the end
                                // of the buffer. In the fast path display == data.
                                char* base =
                                    reinterpret_cast<char*>(out.image->getData()) +
                                    (planar ?
                                        (c * planeByteCount) :
                                        (c * channelByteCount));
                                base -= displayWindow.min.y * yStride;
                                base -= displayWindow.min.x * xStride;
                                frameBuffer.insert(
                                    _layers[layer].channels[c],
                                    Imf::Slice(
                                        _layers[layer].pixelType,
                                        base,
                                        xStride,
                                        yStride,
                                        sampling.x,
                                        sampling.y,
                                        0.F));
                            }
                            imfPart.setFrameBuffer(frameBuffer);
                            if (lineStep > 1)
                            {
                                _readStepped(
                                    imfPart, displayWindow, lineStep,
                                    out.image, imageInfo);
                                return out;
                            }
                            try
                            {
                                imfPart.readPixels(
                                    displayWindow.min.y, displayWindow.max.y);
                            }
                            catch (const std::exception&)
                            {
                                // Still being written, most likely. Take the
                                // scanlines that are there and blank the rest,
                                // so a frame part way through a render shows
                                // what has been rendered of it.
                                const int y = _readScanLines(
                                    imfPart, displayWindow);
                                if (y == displayWindow.min.y)
                                {
                                    // Not even one, so the file is not partly
                                    // written but unreadable. Report it.
                                    throw;
                                }
                                _blankFrom(out.image, displayWindow, y, imageInfo);
                            }
                        }
                        else
                        {
                            if (_numThreads > 1 && _readWindowed(
                                imfPart, _layers[layer], displayWindow,
                                dataWindow, out.image))
                            {
                                return out;
                            }
                            Imf::FrameBuffer frameBuffer;
                            std::vector<char> buf(dataWindow.w() * cb);
                            for (int c = 0; c < channels; ++c)
                            {
                                const ftk::V2I sampling(1, 1);
                                frameBuffer.insert(
                                    _layers[layer].channels[c],
                                    Imf::Slice(
                                        _layers[layer].pixelType,
                                        buf.data() - (dataWindow.min.x * cb) + (c * channelByteCount),
                                        cb,
                                        0,
                                        sampling.x,
                                        sampling.y,
                                        0.F));
                            }
                            imfPart.setFrameBuffer(frameBuffer);
                            bool anyRead = false;
                            int y = displayWindow.min.y;
                            for (; y <= displayWindow.max.y; ++y)
                            {
                                uint8_t* p = out.image->getData() + ((y - displayWindow.min.y) * scb);
                                uint8_t* end = p + scb;
                                // A data window beside the display window
                                // has rows in common with it and no columns.
                                if (y >= intersectedWindow.min.y && y <= intersectedWindow.max.y &&
                                    intersectedWindow.min.x <= intersectedWindow.max.x)
                                {
                                    size_t size = (intersectedWindow.min.x - displayWindow.min.x) * cb;
                                    std::memset(p, 0, size);
                                    p += size;
                                    size = intersectedWindow.w() * cb;
                                    // Between the lines read, the buffer
                                    // still holds the last of them.
                                    if (0 == (y - intersectedWindow.min.y) % lineStep)
                                    {
                                        try
                                        {
                                            imfPart.readPixels(y, y);
                                        }
                                        catch (const std::exception&)
                                        {
                                            // See the other branch: what is
                                            // there is kept, but a file with
                                            // nothing readable in it is an
                                            // error.
                                            if (!anyRead)
                                            {
                                                throw;
                                            }
                                            break;
                                        }
                                        anyRead = true;
                                    }
                                    std::memcpy(
                                        p,
                                        buf.data() + std::max(displayWindow.min.x - dataWindow.min.x, 0) * cb,
                                        size);
                                    p += size;
                                }
                                std::memset(p, 0, end - p);
                            }
                            _blankFrom(out.image, displayWindow, y, imageInfo);
                        }
                    }
                    return out;
                }

            private:
                struct Layer
                {
                    int part = 0;
                    std::vector<std::string> channels;
                    Imf::PixelType pixelType = Imf::PixelType::HALF;
                    //! Whether this layer reads into planes rather than into
                    //! interleaved pixels.
                    bool planar = false;
                    //! Whether this is the picture made from a CXR rather
                    //! than channels of the file.
                    bool beauty = false;
                };

                //! Add the layer that is the picture of a CXR. It is the first
                //! one, and the render as it was before the post processing is
                //! after it with the rest of the channels.
                void _addBeauty()
                {
                    const Imf::Header& header = _f->header(0);
                    for (const char* i : { "R", "G", "B" })
                    {
                        const Imf::Channel* channel = header.channels().findChannel(i);
                        if (!channel || channel->xSampling != 1 || channel->ySampling != 1)
                        {
                            return;
                        }
                    }
                    const ftk::Box2I displayWindow = fromImath(header.displayWindow());
                    ftk::ImageInfo info;
                    info.name = "Beauty";
                    info.size.w = displayWindow.w();
                    info.size.h = displayWindow.h();
                    info.type = ftk::ImageType::RGBA_F16;
                    info.pixelAspectRatio = header.pixelAspectRatio();
                    info.layout.mirror.y = true;
                    _info.video.push_back(info);
                    Layer layer;
                    layer.beauty = true;
                    _layers.push_back(layer);
                }

                //! Read the render and apply the frame buffer's settings.
                std::shared_ptr<ftk::Image> _readBeauty(Imf::InputPart& imfPart)
                {
                    const Imf::Header& header = _f->header(0);
                    const ftk::Box2I displayWindow = fromImath(header.displayWindow());
                    const ftk::Box2I dataWindow = fromImath(header.dataWindow());
                    const int w = dataWindow.w();
                    const int h = dataWindow.h();
                    const size_t size = static_cast<size_t>(w) * h;
                    cxr::Settings settings = cxr::getSettings(header);

                    // Everything at once: each read decodes every channel of
                    // the file.
                    cxr::Planes rgb;
                    cxr::Planes denoised;
                    std::vector<float> alpha(size, 0.F);
                    Imf::FrameBuffer frameBuffer;
                    const auto insert = [&](
                        const std::string& name,
                        std::vector<float>& plane,
                        float fill)
                    {
                        plane.resize(size, 0.F);
                        frameBuffer.insert(name, Imf::Slice::Make(
                            Imf::PixelType::FLOAT,
                            plane.data(),
                            header.dataWindow(),
                            sizeof(float),
                            w * sizeof(float),
                            1,
                            1,
                            fill));
                    };
                    const std::array<std::string, 3> names = { "R", "G", "B" };
                    for (const auto& name : names)
                    {
                        settings.denoise &=
                            header.channels().findChannel("Denoised." + name) != nullptr;
                    }
                    for (int c = 0; c < 3; ++c)
                    {
                        insert(names[c], rgb[c], 0.F);
                        if (settings.denoise)
                        {
                            insert("Denoised." + names[c], denoised[c], 0.F);
                        }
                    }
                    insert("A", alpha, 1.F);
                    imfPart.setFrameBuffer(frameBuffer);
                    try
                    {
                        // A few of the compressed blocks at a time when it is
                        // one thread that decodes them, which costs nothing
                        // and lets a file be closed in between.
                        const int step = _numThreads > 0 ? h : 128;
                        for (int y = dataWindow.min.y; y <= dataWindow.max.y; y += step)
                        {
                            checkCancelled();
                            imfPart.readPixels(y, std::min(y + step - 1, dataWindow.max.y));
                        }
                    }
                    catch (const Cancelled&)
                    {
                        throw;
                    }
                    catch (const std::exception&)
                    {
                        // Keep what there is of a file that is still being
                        // written; see read().
                        const int y = _readScanLines(imfPart, dataWindow);
                        if (y == dataWindow.min.y)
                        {
                            throw;
                        }
                        const size_t start = static_cast<size_t>(y - dataWindow.min.y) * w;
                        for (int c = 0; c < 3; ++c)
                        {
                            std::fill(rgb[c].begin() + start, rgb[c].end(), 0.F);
                            if (settings.denoise)
                            {
                                std::fill(denoised[c].begin() + start, denoised[c].end(), 0.F);
                            }
                        }
                        std::fill(alpha.begin() + start, alpha.end(), 0.F);
                    }

                    if (settings.denoise)
                    {
                        const float amount = settings.denoiseAmount;
                        for (int c = 0; c < 3; ++c)
                        {
                            for (size_t i = 0; i < size; ++i)
                            {
                                rgb[c][i] =
                                    amount * denoised[c][i] + (1.F - amount) * rgb[c][i];
                            }
                        }
                    }
                    checkCancelled();
                    const int threads = std::max(1, _numThreads);
                    cxr::process(rgb, w, h, settings, threads);

                    auto out = ftk::Image::create(_info.video[0]);
                    ftk::ImageTags tags = _info.tags;
                    if (!settings.notApplied.empty())
                    {
                        tags["Not Applied"] = ftk::join(settings.notApplied, ", ");
                    }
                    out->setTags(tags);
                    const ftk::Box2I window = ftk::intersect(displayWindow, dataWindow);
                    if (!(displayWindow == dataWindow))
                    {
                        out->zero();
                    }
                    if (window.min.x > window.max.x || window.min.y > window.max.y)
                    {
                        return out;
                    }
                    half* data = reinterpret_cast<half*>(out->getData());
                    cxr::parallelFor(window.h(), threads, [&](int y0, int y1)
                        {
                            const auto toHalf = [](float v)
                            {
                                return half(std::clamp<float>(v, -HALF_MAX, HALF_MAX));
                            };
                            for (int y = window.min.y + y0; y < window.min.y + y1; ++y)
                            {
                                size_t i =
                                    static_cast<size_t>(y - dataWindow.min.y) * w +
                                    (window.min.x - dataWindow.min.x);
                                half* p = data + 4 * (
                                    static_cast<size_t>(y - displayWindow.min.y) *
                                        displayWindow.w() +
                                    (window.min.x - displayWindow.min.x));
                                for (int x = window.min.x; x <= window.max.x; ++x, ++i, p += 4)
                                {
                                    p[0] = toHalf(rgb[0][i]);
                                    p[1] = toHalf(rgb[1][i]);
                                    p[2] = toHalf(rgb[2][i]);
                                    p[3] = toHalf(alpha[i]);
                                }
                            }
                        });
                    return out;
                }

                //! Read one scanline at a time from the top of the window,
                //! stopping at the first that is not there. Returns the row it
                //! stopped on, which is one past the end when all were read.
                static int _readScanLines(
                    Imf::InputPart& imfPart,
                    const ftk::Box2I& displayWindow)
                {
                    int y = displayWindow.min.y;
                    for (; y <= displayWindow.max.y; ++y)
                    {
                        try
                        {
                            imfPart.readPixels(y, y);
                        }
                        catch (const std::exception&)
                        {
                            break;
                        }
                    }
                    return y;
                }

                //! Read every "step"th line of the frame buffer, which is the
                //! image's, and repeat it over the lines left out. Lines from
                //! the first that does not read are blanked, and a file with
                //! none to read is an error.
                static void _readStepped(
                    Imf::InputPart& imfPart,
                    const ftk::Box2I& displayWindow,
                    int step,
                    const std::shared_ptr<ftk::Image>& image,
                    const ftk::ImageInfo& info)
                {
                    const int channels = ftk::getChannelCount(info.type);
                    const int depth = ftk::getBitDepth(info.type) / 8;
                    const bool planar = ftk::ImageType::RGB_F16_P == info.type;
                    const size_t planes = planar ? channels : 1;
                    const size_t row = static_cast<size_t>(info.size.w) *
                        (planar ? 1 : channels) * depth;
                    const size_t plane = row * info.size.h;
                    uint8_t* data = image->getData();
                    for (int y = displayWindow.min.y; y <= displayWindow.max.y; y += step)
                    {
                        try
                        {
                            imfPart.readPixels(y, y);
                        }
                        catch (const std::exception&)
                        {
                            if (displayWindow.min.y == y)
                            {
                                throw;
                            }
                            _blankFrom(image, displayWindow, y, info);
                            return;
                        }
                        const size_t from = y - displayWindow.min.y;
                        for (int i = y + 1; i < y + step && i <= displayWindow.max.y; ++i)
                        {
                            const size_t to = i - displayWindow.min.y;
                            for (size_t p = 0; p < planes; ++p)
                            {
                                std::memcpy(
                                    data + p * plane + to * row,
                                    data + p * plane + from * row,
                                    row);
                            }
                        }
                    }
                }

                //! Read a data window that is not the display window in one
                //! call, so that OpenEXR decodes its chunks in parallel, then
                //! put the rows in place. False when that could not be done:
                //! the caller then reads line by line, which keeps what there
                //! is of a file still being written.
                static bool _readWindowed(
                    Imf::InputPart& imfPart,
                    const Layer& layer,
                    const ftk::Box2I& displayWindow,
                    const ftk::Box2I& dataWindow,
                    const std::shared_ptr<ftk::Image>& image)
                {
                    const ftk::Box2I window = ftk::intersect(displayWindow, dataWindow);
                    if (window.min.x > window.max.x || window.min.y > window.max.y)
                    {
                        return false;
                    }
                    const ftk::ImageInfo& info = image->getInfo();
                    const int channels = ftk::getChannelCount(info.type);
                    const int channelByteCount = ftk::getBitDepth(info.type) / 8;
                    const size_t cb = static_cast<size_t>(channels) * channelByteCount;
                    const size_t scb = info.size.w * cb;
                    const size_t dataRow = dataWindow.w() * cb;

                    std::vector<char> buf(dataRow * window.h());
                    Imf::FrameBuffer frameBuffer;
                    for (int c = 0; c < channels; ++c)
                    {
                        frameBuffer.insert(
                            layer.channels[c],
                            Imf::Slice(
                                layer.pixelType,
                                buf.data() -
                                    static_cast<ptrdiff_t>(window.min.y) * static_cast<ptrdiff_t>(dataRow) -
                                    static_cast<ptrdiff_t>(dataWindow.min.x) * static_cast<ptrdiff_t>(cb) +
                                    (c * channelByteCount),
                                cb,
                                dataRow,
                                1,
                                1,
                                0.F));
                    }
                    imfPart.setFrameBuffer(frameBuffer);
                    try
                    {
                        imfPart.readPixels(window.min.y, window.max.y);
                    }
                    catch (const std::exception&)
                    {
                        return false;
                    }

                    const size_t left = (window.min.x - displayWindow.min.x) * cb;
                    const size_t size = window.w() * cb;
                    const size_t offset = (window.min.x - dataWindow.min.x) * cb;
                    for (int y = displayWindow.min.y; y <= displayWindow.max.y; ++y)
                    {
                        uint8_t* p = image->getData() + ((y - displayWindow.min.y) * scb);
                        if (y >= window.min.y && y <= window.max.y)
                        {
                            std::memset(p, 0, left);
                            std::memcpy(
                                p + left,
                                buf.data() + (y - window.min.y) * dataRow + offset,
                                size);
                            std::memset(p + left + size, 0, scb - left - size);
                        }
                        else
                        {
                            std::memset(p, 0, scb);
                        }
                    }
                    return true;
                }

                //! Blank the rows from the given one on. The image is not
                //! cleared when it is created, so whatever was not read holds
                //! nothing in particular.
                //!
                //! Zero is black either way. These images are three channel,
                //! so the shader supplies an opaque alpha and there is none
                //! here to get wrong.
                static void _blankFrom(
                    const std::shared_ptr<ftk::Image>& image,
                    const ftk::Box2I& displayWindow,
                    int y,
                    const ftk::ImageInfo& info)
                {
                    if (y > displayWindow.max.y)
                    {
                        return;
                    }
                    const size_t row =
                        static_cast<size_t>(y - displayWindow.min.y);
                    const size_t rows =
                        static_cast<size_t>(displayWindow.max.y - y + 1);
                    const int channels = ftk::getChannelCount(info.type);
                    const int depth = ftk::getBitDepth(info.type) / 8;
                    if (ftk::ImageType::RGB_F16_P == info.type)
                    {
                        // A row of a planar image is one run per plane rather
                        // than a single run.
                        const size_t planeRow =
                            static_cast<size_t>(info.size.w) * depth;
                        const size_t plane = planeRow * info.size.h;
                        for (int c = 0; c < channels; ++c)
                        {
                            std::memset(
                                image->getData() + (c * plane) + (row * planeRow),
                                0,
                                rows * planeRow);
                        }
                    }
                    else
                    {
                        const size_t scb =
                            static_cast<size_t>(info.size.w) * channels * depth;
                        std::memset(
                            image->getData() + (row * scb), 0, rows * scb);
                    }
                }

                std::unique_ptr<Imf::IStream> _s;
                std::unique_ptr<Imf::MultiPartInputFile> _f;
                int _numThreads = 0;
                IOInfo _info;

                //! Read three channel half images into planes.
                //!
                //! There is no three channel half texture on Metal, so an
                //! RGB_F16 upload is widened by the driver every frame; three
                //! single channel planes are not. OpenEXR fills whatever
                //! strides the slices describe, so reading into planes costs
                //! the decode nothing.
                //!
                //! Only where the display and data windows agree: the
                //! windowed read walks scanlines of interleaved pixels, and it
                //! has not been taught to walk three planes.
                //!
                //! Changes the type where it applies, and says whether it did
                //! so the layer can record it. Every other channel count is
                //! left alone -- one, two and four channel images all have a
                //! texture format of their own and are not widened.
                static bool _usePlanes(ftk::ImageInfo& info, bool windowsAgree)
                {
                    const bool out =
                        ftk::ImageType::RGB_F16 == info.type && windowsAgree;
                    if (out)
                    {
                        info.type = ftk::ImageType::RGB_F16_P;
                    }
                    return out;
                }
                std::vector<Layer> _layers;
            };
        }

        Decode::Decode()
        {}

        Decode::~Decode()
        {}

        std::shared_ptr<Decode> Decode::create()
        {
            return std::shared_ptr<Decode>(new Decode);
        }

        IOInfo Decode::getInfo(
            const std::string& fileName,
            const ftk::MemFile* mem)
        {
            return File(fileName, mem).getInfo();
        }

        VideoData Decode::readVideo(
            const std::string& fileName,
            const ftk::MemFile* mem,
            const OTIO_NS::RationalTime& time,
            const IOOptions& options)
        {
            int numThreads = 0;
            if (const auto i = options.find("SeqIO/Parallel");
                i != options.end() && "1" == i->second)
            {
                numThreads = Imf::globalThreadCount();
            }
            if (!mem && isCXR(fileName))
            {
                const MemoryFile file(
                    fileName,
                    numThreads > 0 ?
                        MemoryFile::Use::Waited :
                        (options.count("SeqIO/Thumbnail") ?
                            MemoryFile::Use::Thumbnail :
                            MemoryFile::Use::Frame));
                return File(fileName, &file.getMem(), numThreads).read(fileName, time, options);
            }
            return File(fileName, mem, numThreads).read(fileName, time, options);
        }

        double Decode::getSpeed(const IOInfo& info, double defaultSpeed) const
        {
            double out = defaultSpeed;
            if (const auto i = info.tags.find("FramesPerSecond");
                i != info.tags.end())
            {
                // The frames per second attribute is stored as a rational
                // value: "numerator denominator".
                std::stringstream ss(i->second);
                double n = 0.0;
                double d = 0.0;
                ss >> n >> d;
                if (d != 0.0)
                {
                    out = n / d;
                }
            }
            return out;
        }

    }
}
