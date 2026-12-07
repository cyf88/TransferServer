#include "TransferServer.h"
#include "logger.h"
#include "svac.h"

#include <chrono>
#include <cstring>
#include <ctime>
#include <vector>

namespace {
const int kFramePoolCapacity = 100;
const int kPtsIncrement      = 3600; // 90kHz / 25fps

int64_t steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 从 SVAC ES 的 NALU 头解析安全标志：
// 头字节 bit1 = encryption_idc，bit0 = authentication_idc
struct SvacSecFlags {
    bool sawNalu   = false;
    bool encrypted = false;
    bool signedFlag = false;
};

SvacSecFlags detectSvacSecurity(const uint8_t *data, size_t len)
{
    SvacSecFlags ret;
    if (!data || len < 5) {
        return ret;
    }
    size_t i = 0;
    while (i + 4 <= len) {
        if (data[i] != 0x00 || data[i + 1] != 0x00) {
            ++i;
            continue;
        }
        size_t scLen = 0;
        if (data[i + 2] == 0x01) {
            scLen = 3;
        } else if (i + 4 <= len && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
            scLen = 4;
        } else {
            ++i;
            continue;
        }
        size_t hdrPos = i + scLen;
        if (hdrPos >= len) {
            break;
        }
        uint8_t hdr      = data[hdrPos];
        int nalType      = (hdr >> 2) & 0x0F;
        if (hdr & 0x02) {
            ret.encrypted = true;
        }
        if ((hdr & 0x01) || nalType == NAL_AUTH) {
            ret.signedFlag = true;
        }
        ret.sawNalu = true;
        i = hdrPos + 1;
    }
    return ret;
}

// 支持的视频编码类型（音频/其他流忽略）
bool isVideoCodec(int codecid)
{
    return codecid == PSI_STREAM_VIDEO_SVAC
        || codecid == PSI_STREAM_H264
        || codecid == PSI_STREAM_H265;
}

// 转码输出 stream_type
EPSI_STREAM_TYPE transcodeStreamType(const TransferConfig &cfg)
{
    return (cfg.transcodeFormat == "h265" || cfg.transcodeFormat == "H265")
        ? PSI_STREAM_H265
        : PSI_STREAM_H264;
}

YUVEncoder::CodecType encoderCodecType(const TransferConfig &cfg)
{
    return (cfg.transcodeFormat == "h265" || cfg.transcodeFormat == "H265")
        ? YUVEncoder::CodecType::H265
        : YUVEncoder::CodecType::H264;
}
} // namespace

TransferServer::TransferServer()
    : _running(false)
{
}

TransferServer::~TransferServer()
{
    stop();
    if (_watchdogThread.joinable())
        _watchdogThread.join();
}

bool TransferServer::start(const TransferConfig &cfg)
{
    if (_running) {
        BLOG(warning) << "[TransferServer] already running";
        return true;
    }

    _cfg = cfg;
    _pts = 0;
    _lastError.clear();

    // ===== 初始化软验签器（独立于解密，尽早失败避免资源泄漏）=====
    if (_cfg.verify) {
        if (_cfg.certId.empty()) {
            _cfg.certId = _cfg.channelId; // cert_id 缺省时回退到 channel_id
        }
        if (_cfg.certId.empty()) {
            _lastError = "missing cert_id/channel_id for verify";
            BLOG(error) << "[TransferServer] " << _lastError;
            return false;
        }
        _signatureVerifier = std::make_unique<SignatureVerifier>();
        _signatureVerifier->setResultCallback([this](bool ok, const std::string &detail) {
            recordVerifyResult(ok, detail);
            if (ok)
                BLOG(info) << "[SignatureVerifier] " << detail;
            else
                BLOG(warning) << "[SignatureVerifier] " << detail;
        });
        {
            std::lock_guard<std::mutex> lk(_verifyMutex);
            _verifyStats.enabled = true;
        }
        std::string certPath = _cfg.certDir + "/" + _cfg.certId + "_sign.cer";
        if (!_signatureVerifier->loadCertificate(certPath)) {
            _lastError = "load verify cert failed: " + certPath;
            BLOG(error) << "[TransferServer] " << _lastError;
            return false;
        }
    }

    // ===== 第一步：尽早启动 NetworkReceiver，使 socket 进入监听状态 =====
    _networkReceiver = std::make_shared<NetworkReceiver>(_cfg.protocol, _cfg.recvIp, _cfg.recvPort);
    if (!_networkReceiver->start()) {
        if (_cfg.recvPort != 0) {
            _lastError = "bind recv_port " + std::to_string(_cfg.recvPort) + " failed (端口被占用或无权限)";
        } else {
            _lastError = "network receiver start failed";
        }
        BLOG(error) << "[TransferServer] " << _lastError;
        return false;
    }

    // ===== 第二步：按需初始化解密器 =====
    if (_cfg.decrypt) {
        _decryptor.setVkekMap(_cfg.vkekMap);
        std::string versions;
        for (const auto &kv : _cfg.vkekMap) {
            if (!versions.empty()) versions += ",";
            versions += kv.first;
        }
        BLOG(info) << "[TransferServer] decrypt enabled, vkek_versions=" << (versions.empty() ? "(none)" : versions);
    }

    // ===== 第三步：创建发送器（saveToFile 模式不对外推送，跳过）=====
    if (!_cfg.saveToFile) {
        _psSender = std::make_unique<PSSender>(_cfg.outProtocol, _cfg.dstIp, _cfg.dstPort, _cfg.ssrc);
    }

    // ===== 打开保存文件 =====
    openSaveFiles();

    // ===== 第四步：搭建回调链 =====
    // RTP 输入 -> RtpReceiver
    _networkReceiver->setCallback([this](const uint8_t *data, size_t len) {
        _lastRecvMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count());
        if (_cfg.protocol == Protocol::TCP) {
            _rtpReceiver.inputTcp(data, len);
        } else {
            _rtpReceiver.inputUdp(data, len);
        }
    });

    // RTP 重组出 PS -> 保存接收流(PS) + PsDemuxer 解复用出 ES
    _rtpReceiver.setPsCallback([this](const uint8_t *psData, size_t psLen) {
        writeRecvStream(psData, psLen);
        _demuxer.input(psData, psLen);
    });

    // 解复用出 ES 数据包 -> （SVAC 解密） -> onVideoFrame
    _demuxer.setPacketCallback([this](int codecid, int flags, int64_t /*pts*/, int64_t /*dts*/,
                                      const uint8_t *data, size_t len) {
        if (!isVideoCodec(codecid)) {
            return; // 忽略音频及其他非视频流
        }
        _inputCodecid = codecid; // 记录输入编码类型
        bool keyFrame = (flags & MPEG_FLAG_IDR_FRAME) != 0;
        // 软验签（独立于解密，喂原始 SVAC 流）
        if (_signatureVerifier && codecid == PSI_STREAM_VIDEO_SVAC) {
            _signatureVerifier->input(data, len);
        }
        // 只有 SVAC 视频涉及加解密
        if (_cfg.decrypt && codecid == PSI_STREAM_VIDEO_SVAC) {
            _decryptor.input(data, len);
            // 解密器在解密前已解析原始 NALU 头，可直接得到加密/签名标志
            observeSecurity(_decryptor.hasFrameInfo(), _decryptor.streamEncrypted(), _decryptor.streamSigned());
        } else {
            if (codecid == PSI_STREAM_VIDEO_SVAC) {
                SvacSecFlags sec = detectSvacSecurity(data, len);
                observeSecurity(sec.sawNalu, sec.encrypted, sec.signedFlag);
            }
            onVideoFrame(codecid, const_cast<uint8_t *>(data), len, keyFrame);
        }
    });

    // 解密后的 SVAC 帧 -> onVideoFrame
    _decryptor.setFrameCallback([this](const uint8_t *frameData, size_t frameLength, bool isKeyFrame) {
        onVideoFrame(PSI_STREAM_VIDEO_SVAC, const_cast<uint8_t *>(frameData), frameLength, isKeyFrame);
    });

    // ===== 第五步：启动发送线程（转码路径），否则直接标记运行 =====
    _running = true;
    _lastRecvMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count());
    if (_cfg.transcode) {
        _sendThread = std::thread(&TransferServer::sendLoop, this);
    }
    if (_cfg.idleTimeoutSec > 0) {
        _watchdogThread = std::thread(&TransferServer::watchdogLoop, this);
    }

    if (_cfg.saveToFile) {
        BLOG(info) << "[TransferServer] started(save): recv " << _cfg.recvIp << ":" << _cfg.recvPort
                   << " -> recv_file " << _cfg.recvFilePath
                   << " / out_file " << _cfg.outFilePath
                   << ", decrypt=" << (_cfg.decrypt ? "on" : "off")
                   << ", transcode=" << (_cfg.transcode ? _cfg.transcodeFormat : "off");
    } else {
        BLOG(info) << "[TransferServer] started: recv " << _cfg.recvIp << ":" << _cfg.recvPort
                   << " -> send " << _cfg.dstIp << ":" << _cfg.dstPort
                   << ", decrypt=" << (_cfg.decrypt ? "on" : "off")
                   << ", transcode=" << (_cfg.transcode ? _cfg.transcodeFormat : "off");
    }
    return true;
}

void TransferServer::stop()
{
    bool wasRunning = _running.exchange(false);
    _stoppedMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()).count());
    if (_networkReceiver)
        _networkReceiver->stop();
    if (_sendThread.joinable())
        _sendThread.join();
    closeSaveFiles();
    if (wasRunning)
        BLOG(info) << "[TransferServer] stopped";
}

bool TransferServer::updateVkekMap(const VKEKMap &vkekMap)
{
    if (!_cfg.decrypt) return false;

    {
        std::lock_guard<std::mutex> lk(_vkekCfgMutex);
        for (const auto &kv : vkekMap) {
            _cfg.vkekMap[kv.first] = kv.second;
        }
    }
    _decryptor.updateVkekMap(vkekMap);

    std::string versions;
    for (const auto &kv : vkekMap) {
        if (!versions.empty()) versions += ",";
        versions += kv.first;
    }
    BLOG(info) << "[TransferServer] vkek updated, updated_versions=" << versions;
    return true;
}

std::vector<std::string> TransferServer::vkekVersions() const
{
    std::lock_guard<std::mutex> lk(_vkekCfgMutex);
    std::vector<std::string> versions;
    versions.reserve(_cfg.vkekMap.size());
    for (const auto &kv : _cfg.vkekMap) versions.push_back(kv.first);
    return versions;
}

bool TransferServer::sendOut(const uint8_t *data, size_t len, EPSI_STREAM_TYPE streamType, bool keyFrame)
{
    if (!_psSender) {
        return true;
    }
    _pts += kPtsIncrement;
    bool ok = _psSender->sendData(data, len, streamType, _pts, _pts, keyFrame);
    noteSendResult(ok);
    return ok;
}

void TransferServer::noteSendResult(bool ok)
{
    if (ok) {
        _sendFailStreak.store(0);
        _firstSendFailMs.store(0);
        return;
    }

    int64_t now   = steadyNowMs();
    int64_t first = _firstSendFailMs.load();
    if (first == 0) {
        _firstSendFailMs.store(now);
        first = now;
    }
    int streak = _sendFailStreak.fetch_add(1) + 1;

    bool hitFrames  = _cfg.sendFailFrames > 0 && streak >= _cfg.sendFailFrames;
    bool hitSeconds = _cfg.sendFailSeconds > 0 &&
                      now - first >= static_cast<int64_t>(_cfg.sendFailSeconds) * 1000;

    if (!_outputFailed.load() && (hitFrames || hitSeconds)) {
        _outputFailed.store(true);
        BLOG(warning) << "[TransferServer] 输出连续发送失败 streak=" << streak
                      << " 持续=" << (now - first) << "ms，标记为不可达，等待自动停止";
    }
}

void TransferServer::watchdogLoop()
{
    while (_running) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!_running)
            break;
        if (_cfg.idleTimeoutSec <= 0)
            break;
        int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - _lastRecvMs.load() >= static_cast<int64_t>(_cfg.idleTimeoutSec) * 1000) {
            BLOG(info) << "[TransferServer] 收流空闲超过 " << _cfg.idleTimeoutSec << " 秒，自动停止";
            stop();
            break;
        }
    }
}

void TransferServer::openSaveFiles()
{
    if (!_cfg.saveToFile)
        return;

    std::lock_guard<std::mutex> lk(_fileMutex);
    if (!_cfg.recvFilePath.empty()) {
        _recvFile = fopen(_cfg.recvFilePath.c_str(), "wb");
        if (!_recvFile)
            BLOG(error) << "[TransferServer] open recv file failed: " << _cfg.recvFilePath;
    }
    if (!_cfg.outFilePath.empty()) {
        _outFile = fopen(_cfg.outFilePath.c_str(), "wb");
        if (!_outFile)
            BLOG(error) << "[TransferServer] open out file failed: " << _cfg.outFilePath;
    }
}

void TransferServer::writeRecvStream(const uint8_t *data, size_t len)
{
    if (!_cfg.saveToFile || !data || len == 0)
        return;
    std::lock_guard<std::mutex> lk(_fileMutex);
    if (_recvFile) {
        fwrite(data, 1, len, _recvFile);
        fflush(_recvFile);
    }
}

void TransferServer::writeOutStream(const uint8_t *data, size_t len)
{
    if (!_cfg.saveToFile || !data || len == 0)
        return;
    std::lock_guard<std::mutex> lk(_fileMutex);
    if (_outFile) {
        fwrite(data, 1, len, _outFile);
        fflush(_outFile);
    }
}

void TransferServer::closeSaveFiles()
{
    std::lock_guard<std::mutex> lk(_fileMutex);
    if (_recvFile) {
        fclose(_recvFile);
        _recvFile = nullptr;
    }
    if (_outFile) {
        fclose(_outFile);
        _outFile = nullptr;
    }
}

void TransferServer::observeSecurity(bool sawNalu, bool encrypted, bool signedFlag)
{
    if (!sawNalu) {
        return;
    }
    if (encrypted) {
        _inputEncrypted.store(1);
    } else if (_inputEncrypted.load() < 0) {
        _inputEncrypted.store(0);
    }
    if (signedFlag) {
        _inputSigned.store(1);
    } else if (_inputSigned.load() < 0) {
        _inputSigned.store(0);
    }
}

void TransferServer::recordVerifyResult(bool ok, const std::string &detail)
{
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char buf[32] = {0};
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);

    std::lock_guard<std::mutex> lk(_verifyMutex);
    _verifyStats.enabled   = true;
    _verifyStats.hasResult = true;
    _verifyStats.lastOk    = ok;
    _verifyStats.detail    = detail;
    _verifyStats.lastTime  = buf;
    if (ok) {
        ++_verifyStats.success;
    } else {
        ++_verifyStats.fail;
    }
}

TransferServer::VerifySnapshot TransferServer::verifyInfo() const
{
    std::lock_guard<std::mutex> lk(_verifyMutex);
    return _verifyStats;
}

void TransferServer::onVideoFrame(int codecid, uint8_t *data, size_t len, bool keyFrame)
{
    if (!data || len == 0)
        return;

    // 判断是否需要转码：未开启转码，或输入编码与目标编码一致时，直接透传
    bool needTranscode = _cfg.transcode;
    if (needTranscode) {
        EPSI_STREAM_TYPE targetType = transcodeStreamType(_cfg);
        if (static_cast<EPSI_STREAM_TYPE>(codecid) == targetType) {
            needTranscode = false;
            BLOG(info) << "[TransferServer] input codec matches target, skip transcode";
        }
    }

    if (!needTranscode) {
        // 透传：保存裸流(ES) + (可选) 按原始编码重新封装推送
        writeOutStream(data, len);
        sendOut(data, len, static_cast<EPSI_STREAM_TYPE>(codecid), keyFrame);
        return;
    }

    // 转码：解码 -> 编码
    Frame f;
    f.data.assign(data, data + len);
    f.size       = len;
    f.keyFrame   = keyFrame;
    f.width      = 0;
    f.height     = 0;
    f.timestamp  = 0;

    if (codecid == PSI_STREAM_VIDEO_SVAC) {
        if (!_svacDecoder) {
            _svacDecoder = std::make_unique<SVACDecoder>(0);
            if (!_svacDecoder->loadLibrary(_cfg.decoderLibPath)) {
                BLOG(error) << "[TransferServer] load SVAC decoder library failed: " << _cfg.decoderLibPath;
                _svacDecoder.reset();
                return;
            }
            _svacDecoder->setOnDecode([this](const Frame &frame) { onDecodedYuv(frame); });
        }
        _svacDecoder->inputFrame(f);
    } else if (codecid == PSI_STREAM_H264 || codecid == PSI_STREAM_H265) {
        if (!_ffmpegDecoder) {
            FFmpegDecoder::Codec codec = (codecid == PSI_STREAM_H265)
                ? FFmpegDecoder::Codec::H265
                : FFmpegDecoder::Codec::H264;
            _ffmpegDecoder = std::make_unique<FFmpegDecoder>(codec);
            _ffmpegDecoder->setOnDecode([this](const Frame &frame) { onDecodedYuv(frame); });
        }
        _ffmpegDecoder->inputFrame(f);
    }
    // 其他视频编码：暂不支持转码，忽略
}

void TransferServer::onDecodedYuv(const Frame &frame)
{
    YUVEncoder::CodecType codecType = encoderCodecType(_cfg);
    _width.store(frame.width);
    _height.store(frame.height);

    std::lock_guard<std::mutex> lk(_poolMutex);
    if (!_framePool) {
        _framePool  = std::make_unique<FramePool>(kFramePoolCapacity, frame.width, frame.height);
        _yuvEncoder = std::make_unique<YUVEncoder>(codecType, frame.width, frame.height, _cfg.fps, _cfg.bitrate);
    }
    FramePool *pool = _framePool.get();
    if (!pool)
        return;
    Frame *slot = pool->getWriteFrame();
    if (!slot)
        return;
    slot->data      = frame.data;
    slot->size      = frame.data.size();
    slot->width     = frame.width;
    slot->height    = frame.height;
    slot->keyFrame  = frame.keyFrame;
    slot->timestamp = frame.timestamp;
    pool->commitWrite();
}

void TransferServer::sendLoop()
{
    bool encoderCallbackSet = false;
    EPSI_STREAM_TYPE streamType = transcodeStreamType(_cfg);

    while (_running) {
        Frame *frame    = nullptr;
        YUVEncoder *enc = nullptr;
        {
            std::lock_guard<std::mutex> lk(_poolMutex);
            if (_framePool)
                frame = _framePool->getFrame();
            enc = _yuvEncoder.get();

            if (enc && !encoderCallbackSet) {
                enc->setOnEncoded([this, streamType](const Frame &encoded) {
                    if (encoded.data.empty())
                        return;
                    // 保存转码后的裸流(ES)
                    writeOutStream(encoded.data.data(), encoded.data.size());
                    sendOut(encoded.data.data(), encoded.data.size(), streamType, encoded.keyFrame);
                });
                encoderCallbackSet = true;
            }
        }

        if (frame && enc) {
            enc->inputFrame(*frame);
            {
                std::lock_guard<std::mutex> lk(_poolMutex);
                if (_framePool)
                    _framePool->releaseFrame();
            }
        } else if (!frame) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}
