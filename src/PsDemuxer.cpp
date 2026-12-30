#include "PsDemuxer.h"
#include "SvacPsDemuxer.h"
#include "mpeg-ps.h"
#include "logger.h"

#include <utility>

namespace {
// 海康 PS 的 PSM 可能在第 8 帧左右才出现；在此之前缓存数据用于探测。
constexpr size_t kProbeLimit = 2 * 1024 * 1024;
constexpr size_t kProbeStep = 4096;
}

PsDemuxer::PsDemuxer()
{
    _demuxer = ps_demuxer_create(&PsDemuxer::onPacket, this);
    if (!_demuxer) {
        BLOG(error) << "[PsDemuxer] ps_demuxer_create failed";
    }
}

PsDemuxer::~PsDemuxer()
{
    if (_demuxer) {
        ps_demuxer_destroy(_demuxer);
        _demuxer = nullptr;
    }
}

void PsDemuxer::setPacketCallback(PacketCallback cb)
{
    _cb = std::move(cb);
}

int PsDemuxer::onPacket(void *param, int /*stream*/, int codecid, int flags, int64_t pts, int64_t dts,
                        const void *data, size_t bytes)
{
    PsDemuxer *self = static_cast<PsDemuxer *>(param);
    if (self->_cb) {
        self->_cb(codecid, flags, pts, dts, static_cast<const uint8_t *>(data), bytes);
    }
    return 0;
}

void PsDemuxer::switchToSvac()
{
    _mode = Mode::Svac;
    _svacDemuxer = std::make_unique<SvacPsDemuxer>();
    _svacDemuxer->setOnPacket([this](int /*stream*/, int codecId, int flags, int64_t pts, int64_t dts,
                                     const uint8_t *data, size_t bytes) {
        if (_cb) {
            _cb(codecId, flags, pts, dts, data, bytes);
        }
    });
}

void PsDemuxer::switchToLibmpeg()
{
    _mode = Mode::Libmpeg;
    _svacDemuxer.reset();
    BLOG(info) << "[PsDemuxer] 非 SVAC PS，使用 libmpeg 解复用";
}

bool PsDemuxer::feedLibmpeg(const uint8_t *data, size_t len)
{
    if (!_demuxer || !data || len == 0) {
        return false;
    }
    int n = ps_demuxer_input(_demuxer, data, len);
    if (n < 0) {
        BLOG(error) << "[PsDemuxer] ps_demuxer_input error: " << n;
        return false;
    }
    return true;
}

bool PsDemuxer::input(const uint8_t *data, size_t len)
{
    if (!data || len == 0) {
        return false;
    }

    if (_mode == Mode::Probe) {
        _probeBuf.insert(_probeBuf.end(), data, data + len);
        if (_probeBuf.size() >= _nextProbeSize) {
            const int codec = SvacPsDemuxer::probeVideoCodec(_probeBuf.data(), _probeBuf.size());
            if (codec == PSI_STREAM_VIDEO_SVAC) {
                BLOG(info) << "[PsDemuxer] 检测到 SVAC PS，启用专用重组";
                switchToSvac();
            } else if (codec >= 0) {
                BLOG(info) << "[PsDemuxer] 检测到非 SVAC PS codec=" << codec;
                switchToLibmpeg();
            } else if (_probeBuf.size() >= kProbeLimit) {
                BLOG(warning) << "[PsDemuxer] " << _probeBuf.size()
                              << " 字节内未找到 PSM，回退 libmpeg";
                switchToLibmpeg();
            } else {
                _nextProbeSize = _probeBuf.size() + kProbeStep;
            }
        }

        if (_mode == Mode::Probe) {
            return true;
        }

        std::vector<uint8_t> buffered;
        buffered.swap(_probeBuf);
        _nextProbeSize = 0;
        if (_mode == Mode::Svac) {
            if (_svacDemuxer) _svacDemuxer->feed(buffered.data(), buffered.size());
            return true;
        }
        return feedLibmpeg(buffered.data(), buffered.size());
    }

    if (_mode == Mode::Svac) {
        if (_svacDemuxer) _svacDemuxer->feed(data, len);
        return true;
    }

    return feedLibmpeg(data, len);
}

void PsDemuxer::reset()
{
    if (_demuxer) {
        ps_demuxer_destroy(_demuxer);
        _demuxer = nullptr;
    }
    _demuxer = ps_demuxer_create(&PsDemuxer::onPacket, this);
    _svacDemuxer.reset();
    _mode = Mode::Probe;
    _probeBuf.clear();
    _nextProbeSize = 0;
}
