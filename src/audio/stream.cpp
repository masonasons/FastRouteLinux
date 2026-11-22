#include "audio.h"
#include "util.h"

#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <strings.h>
#include <deque>
#include <mutex>
#include <vector>

extern "C" {
#define OV_EXCLUDE_STATIC_CALLBACKS   // the stock callback sets are for files
#include <vorbis/vorbisfile.h>
#include <opusfile.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}
#include "resample.h"

// ---------------------------------------------------------------------------
// Internet audio streams
//
// Two decoders, because no one of them covers the formats people actually
// stream. Ogg Vorbis and Opus go to libvorbis and libopus, the reference
// decoders, which are built into FastRoute; everything else - MP3, AAC, FLAC,
// and whatever other container turns up - goes to the system's FFmpeg. On
// Windows that second path was Media Foundation, which fetched for itself; here
// both paths read from the one curl connection, so a reconnect means the same
// thing whichever decoder is behind it.
//
// Which one is used is decided by looking at the first bytes rather than the
// file extension: an Icecast mount point rarely has one, and a Content-Type
// header is only as honest as the server sending it.
// ---------------------------------------------------------------------------

namespace {

static void SleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// A stream that has stopped and is waiting to be retried should notice being
// stopped promptly, so the wait is in small pieces.
static bool SleepUnlessStopped(std::atomic<bool>& stop, int ms)
{
    for (int left = ms; left > 0 && !stop.load(); left -= 100)
        SleepMs(left < 100 ? left : 100);
    return !stop.load();
}

// ---------------------------------------------------------------------------
// HTTP, over curl
//
// curl hands data over as it arrives, through a callback; both decoders want
// to pull it, a read at a time. So the transfer runs on curl's multi interface
// from inside Read: when there is nothing buffered, Read lets curl run until
// something is, and otherwise leaves the socket alone. That keeps the server's
// own flow control working - a file over HTTP is not fetched any faster than
// the stream block takes it - and needs no thread of its own.
//
// Proxies come from the usual environment variables (http_proxy, https_proxy,
// no_proxy), which curl reads by itself, in place of WinHTTP's automatic proxy.
// ---------------------------------------------------------------------------
static void CurlGlobalInit()
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

class HttpSource
{
public:
    explicit HttpSource(std::atomic<bool>* stop) : m_stop(stop) {}
    ~HttpSource() { Close(); }

    bool Open(const std::wstring& url, std::wstring* err)
    {
        Close();
        CurlGlobalInit();

        const std::string u8 = ToUtf8(Trim(url));
        std::string host;
        {
            CURLU* cu = curl_url();
            char* h = nullptr;
            const bool ok = cu &&
                curl_url_set(cu, CURLUPART_URL, u8.c_str(), CURLU_GUESS_SCHEME) == CURLUE_OK &&
                curl_url_get(cu, CURLUPART_HOST, &h, 0) == CURLUE_OK && h;
            if (h) { host = h; curl_free(h); }
            if (cu) curl_url_cleanup(cu);
            if (!ok)
            {
                if (err) *err = L"That is not an address FastRoute can open: " + url;
                return false;
            }
        }
        m_host = FromUtf8(host);

        m_easy = curl_easy_init();
        m_multi = curl_multi_init();
        if (!m_easy || !m_multi)
        {
            if (err) *err = L"No HTTP session could be opened.";
            return false;
        }

        curl_easy_setopt(m_easy, CURLOPT_URL, u8.c_str());
        // http and https only: a stream address is not a way to read files
        // off this machine or anywhere else curl knows how to reach.
        curl_easy_setopt(m_easy, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(m_easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(m_easy, CURLOPT_DEFAULT_PROTOCOL, "http");
        curl_easy_setopt(m_easy, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(m_easy, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(m_easy, CURLOPT_USERAGENT, "FastRoute");
        curl_easy_setopt(m_easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(m_easy, CURLOPT_ERRORBUFFER, m_errBuf);
        curl_easy_setopt(m_easy, CURLOPT_WRITEFUNCTION, &HttpSource::OnData);
        curl_easy_setopt(m_easy, CURLOPT_WRITEDATA, this);
        // A stalled stream must not wedge the thread; the read loop treats a
        // timeout as a dropped connection and reconnects. Fifteen seconds to
        // connect, and a connection that has carried nothing at all for
        // fifteen seconds is a dead one.
        curl_easy_setopt(m_easy, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(m_easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(m_easy, CURLOPT_LOW_SPEED_TIME, 15L);

        // Shoutcast servers answer with metadata interleaved into the audio
        // unless asked not to. Not asking is how you get clicks every 8 KB.
        m_headers = curl_slist_append(m_headers, "Icy-MetaData: 0");
        curl_easy_setopt(m_easy, CURLOPT_HTTPHEADER, m_headers);
        // An old Shoutcast server answers "ICY 200 OK" rather than HTTP/1.x,
        // which curl no longer recognises as a status line. Allowed through as
        // HTTP/0.9, the whole answer arrives as the body, and the ICY header is
        // read and taken off the front of it below.
        curl_easy_setopt(m_easy, CURLOPT_HTTP09_ALLOWED, 1L);

        curl_multi_add_handle(m_multi, m_easy);

        // Run until the first audio arrives, the transfer ends, or the
        // fifteen seconds are up, so that a server that answers with an error
        // page is reported as that rather than as audio nobody can decode.
        const unsigned long long until = TickMs() + 15000;
        while (m_buf.empty() && !m_done && TickMs() < until && !Stopped())
            Pump(100);

        long status = 0;
        curl_easy_getinfo(m_easy, CURLINFO_RESPONSE_CODE, &status);
        if (!TakeIcyHeader(until, &status, err)) return false;
        if (m_buf.empty() && m_done && m_result != CURLE_OK)
        {
            if (err) *err = FormatW(L"No answer from %s (%s).", m_host.c_str(),
                                    CurlText(m_result).c_str());
            return false;
        }
        if (status && (status < 200 || status >= 300))
        {
            if (err) *err = FormatW(L"%s answered %ld rather than sending audio.",
                                    m_host.c_str(), status);
            return false;
        }
        if (m_buf.empty())
        {
            if (err) *err = m_done
                ? FormatW(L"%s answered but sent nothing.", m_host.c_str())
                : FormatW(L"%s did not answer within fifteen seconds.", m_host.c_str());
            return false;
        }

        const char* type = nullptr;
        if (m_type.empty() &&
            curl_easy_getinfo(m_easy, CURLINFO_CONTENT_TYPE, &type) == CURLE_OK && type)
            m_type = FromUtf8(type);
        return true;
    }

    void Close()
    {
        if (m_multi && m_easy) curl_multi_remove_handle(m_multi, m_easy);
        if (m_easy) { curl_easy_cleanup(m_easy); m_easy = nullptr; }
        if (m_multi) { curl_multi_cleanup(m_multi); m_multi = nullptr; }
        if (m_headers) { curl_slist_free_all(m_headers); m_headers = nullptr; }
        m_buf.clear();
        m_done = false;
        m_result = CURLE_OK;
        m_type.clear();
    }

    // Blocking. 0 means the stream ended, which for a live source means it
    // dropped; negative means it failed outright or the block was stopped.
    int Read(void* buf, int n)
    {
        if (!m_easy || n <= 0) return -1;
        while (m_buf.empty())
        {
            if (Stopped()) return -1;
            if (m_done) return m_result == CURLE_OK ? 0 : -1;
            Pump(100);
        }
        const size_t take = std::min(m_buf.size(), (size_t)n);
        std::copy(m_buf.begin(), m_buf.begin() + (std::ptrdiff_t)take,
                  static_cast<char*>(buf));
        m_buf.erase(m_buf.begin(), m_buf.begin() + (std::ptrdiff_t)take);
        return (int)take;
    }

    const std::wstring& ContentType() const { return m_type; }

private:
    bool Stopped() const { return m_stop && m_stop->load(); }

    // Waits until `n` bytes are buffered, or the transfer ends, or time is up.
    void Fill(size_t n, unsigned long long until)
    {
        while (m_buf.size() < n && !m_done && TickMs() < until && !Stopped())
            Pump(100);
    }

    // A Shoutcast v1 answer: "ICY 200 OK", headers, a blank line, audio. Its
    // status is taken as an HTTP one and the header block is removed, so the
    // decoders see only audio. False, with `err` set, for a header that never
    // ends - which is not a stream at all.
    bool TakeIcyHeader(unsigned long long until, long* status, std::wstring* err)
    {
        Fill(4, until);
        if (m_buf.size() < 4 || !std::equal(m_buf.begin(), m_buf.begin() + 4, "ICY "))
            return true;

        const size_t kMax = 16384;
        const char* kEnd = "\r\n\r\n";
        size_t end = std::string::npos;
        for (;;)
        {
            auto at = std::search(m_buf.begin(), m_buf.end(), kEnd, kEnd + 4);
            if (at != m_buf.end()) { end = (size_t)(at - m_buf.begin()) + 4; break; }
            if (m_buf.size() >= kMax || m_done || TickMs() >= until || Stopped()) break;
            Fill(m_buf.size() + 1, until);
        }
        if (end == std::string::npos)
        {
            if (err) *err = FormatW(L"%s answered with a Shoutcast header that never ended.",
                                    m_host.c_str());
            return false;
        }

        const std::string head(m_buf.begin(), m_buf.begin() + (std::ptrdiff_t)end);
        m_buf.erase(m_buf.begin(), m_buf.begin() + (std::ptrdiff_t)end);
        *status = strtol(head.c_str() + 4, nullptr, 10);

        // content-type, matched without regard to case as HTTP headers are.
        size_t line = 0;
        while ((line = head.find("\r\n", line)) != std::string::npos)
        {
            line += 2;
            if (strncasecmp(head.c_str() + line, "content-type:", 13) == 0)
            {
                size_t v = line + 13, e = head.find("\r\n", v);
                while (v < e && head[v] == ' ') ++v;
                m_type = FromUtf8(head.substr(v, e - v));
            }
        }

        // The audio proper has to have started too, as for any other answer.
        Fill(1, until);
        return true;
    }

    // One turn of curl: wait up to `ms` for the socket, then let it work.
    void Pump(int ms)
    {
        int running = 0;
        curl_multi_poll(m_multi, nullptr, 0, ms, nullptr);
        curl_multi_perform(m_multi, &running);

        int left = 0;
        while (CURLMsg* msg = curl_multi_info_read(m_multi, &left))
        {
            if (msg->msg == CURLMSG_DONE && msg->easy_handle == m_easy)
            {
                m_done = true;
                m_result = msg->data.result;
            }
        }
        if (!running) m_done = true;
    }

    static size_t OnData(char* p, size_t size, size_t n, void* self)
    {
        HttpSource* me = static_cast<HttpSource*>(self);
        me->m_buf.insert(me->m_buf.end(), p, p + size * n);
        return size * n;
    }

    std::wstring CurlText(CURLcode rc) const
    {
        return FromUtf8(m_errBuf[0] ? m_errBuf : curl_easy_strerror(rc));
    }

    std::atomic<bool>* m_stop;
    CURL* m_easy = nullptr;
    CURLM* m_multi = nullptr;
    curl_slist* m_headers = nullptr;
    std::deque<char> m_buf;
    bool m_done = false;
    CURLcode m_result = CURLE_OK;
    char m_errBuf[CURL_ERROR_SIZE] = { 0 };
    std::wstring m_host;
    std::wstring m_type;
};


// ---------------------------------------------------------------------------

// What a Read gave back. Positive is a frame count.
enum { kNothingYet = 0, kFailed = -1, kEnded = -2 };

class Decoder
{
public:
    virtual ~Decoder() {}
    // Fills `out` with interleaved stereo at the session rate and returns the
    // frame count, or one of the three above. Nothing-yet and ended are worth
    // telling apart: a live stream hands back nothing all the time, and
    // treating that as the end would reconnect every few milliseconds.
    virtual int Read(std::vector<float>& out) = 0;
};

// Down to stereo: everything past the second channel is folded in, and mono
// is doubled, so the bus always gets two. Planar in, interleaved out.
static void FoldToStereo(const float* const* pcm, int channels, size_t frames,
                         std::vector<float>& stereo)
{
    stereo.resize(frames * kChannels);
    for (size_t i = 0; i < frames; ++i)
    {
        float l = pcm[0][i];
        float r = (channels > 1) ? pcm[1][i] : l;
        for (int c = 2; c < channels; ++c)
        {
            float extra = pcm[c][i] * 0.5f;
            l += extra;
            r += extra;
        }
        stereo[i * kChannels + 0] = l;
        stereo[i * kChannels + 1] = r;
    }
}

// The read callback both vorbisfile and opusfile take has the same shape.
static int OggRead(void* src, unsigned char* buf, int n)
{
    int got = static_cast<HttpSource*>(src)->Read(buf, n);
    return got < 0 ? 0 : got;   // both libraries treat 0 as the end
}

class VorbisDecoder : public Decoder
{
public:
    VorbisDecoder(HttpSource* http, int rateOut) : m_http(http), m_rateOut(rateOut) {}

    ~VorbisDecoder() override { if (m_open) ov_clear(&m_vf); }

    bool Start(const std::vector<char>& sniff, std::wstring* err)
    {
        ov_callbacks cb{};
        cb.read_func = [](void* p, size_t sz, size_t n, void* src) -> size_t {
            return (size_t)OggRead(src, (unsigned char*)p, (int)(sz * n));
        };
        // No seek, tell or close: this is a stream, not a file.
        int rc = ov_open_callbacks(m_http, &m_vf, sniff.data(), (long)sniff.size(), cb);
        if (rc < 0)
        {
            if (err) *err = FormatW(L"The Ogg Vorbis stream could not be read (%d).", rc);
            return false;
        }
        m_open = true;

        vorbis_info* vi = ov_info(&m_vf, -1);
        if (!vi) { if (err) *err = L"The Ogg Vorbis stream has no audio in it."; return false; }
        m_channels = vi->channels;
        m_conv.Prepare(vi->rate, m_rateOut);
        return true;
    }

    int Read(std::vector<float>& out) override
    {
        float** pcm = nullptr;
        int bs = 0;
        long got = ov_read_float(&m_vf, &pcm, 4096, &bs);
        if (got == 0) return kEnded;
        // A hole is a gap in the stream, not the end of it: keep going.
        if (got < 0)  return (got == OV_HOLE) ? kNothingYet : kFailed;

        // A chained stream can change its rate or channel count at a new
        // logical stream, which is how some servers move between programmes.
        if (vorbis_info* vi = ov_info(&m_vf, -1))
        {
            m_channels = vi->channels;
            m_conv.Prepare(vi->rate, m_rateOut);
        }
        FoldToStereo(pcm, m_channels, (size_t)got, m_stereo);

        out.clear();
        m_conv.Run(m_stereo.data(), (size_t)got, out);
        return (int)(out.size() / kChannels);
    }

private:
    HttpSource* m_http;
    int m_rateOut;
    OggVorbis_File m_vf{};
    bool m_open = false;
    int m_channels = 2;
    std::vector<float> m_stereo;
    Converter m_conv;
};

class OpusDecoder : public Decoder
{
public:
    OpusDecoder(HttpSource* http, int rateOut) : m_http(http), m_rateOut(rateOut) {}

    ~OpusDecoder() override { if (m_of) op_free(m_of); }

    bool Start(const std::vector<char>& sniff, std::wstring* err)
    {
        OpusFileCallbacks cb{};
        cb.read = [](void* src, unsigned char* buf, int n) -> int {
            return OggRead(src, buf, n);
        };
        int rc = 0;
        m_of = op_open_callbacks(m_http, &cb,
                                 (const unsigned char*)sniff.data(), sniff.size(), &rc);
        if (!m_of)
        {
            if (err) *err = FormatW(L"The Opus stream could not be read (%d).", rc);
            return false;
        }
        // Opus is always 48 kHz by definition, whatever went into it.
        m_conv.Prepare(48000, m_rateOut);
        return true;
    }

    int Read(std::vector<float>& out) override
    {
        m_stereo.resize(4096 * kChannels);
        int got = op_read_float_stereo(m_of, m_stereo.data(), (int)m_stereo.size());
        if (got == 0) return kEnded;
        if (got < 0)  return (got == OP_HOLE) ? kNothingYet : kFailed;

        out.clear();
        m_conv.Run(m_stereo.data(), (size_t)got, out);
        return (int)(out.size() / kChannels);
    }

private:
    HttpSource* m_http;
    int m_rateOut;
    OggOpusFile* m_of = nullptr;
    std::vector<float> m_stereo;
    Converter m_conv;
};

// Everything else: MP3, AAC (raw ADTS or in MP4), FLAC, and any container the
// system's FFmpeg knows. It reads from the same connection the sniff came
// from, through a custom AVIOContext, so the bytes already taken for the
// sniff are handed over first and nothing is fetched twice.
//
// FFmpeg is only asked to demux and decode. The fold to stereo and the rate
// conversion are the same as the Ogg path's, so a stream sounds the same
// whichever decoder it happens to land on.
class FfDecoder : public Decoder
{
public:
    FfDecoder(HttpSource* http, int rateOut) : m_http(http), m_rateOut(rateOut) {}

    ~FfDecoder() override
    {
        if (m_frame) av_frame_free(&m_frame);
        if (m_pkt) av_packet_free(&m_pkt);
        if (m_swr) swr_free(&m_swr);
        if (m_dec) avcodec_free_context(&m_dec);
        if (m_fmt) avformat_close_input(&m_fmt);
        if (m_io)
        {
            av_freep(&m_io->buffer);
            avio_context_free(&m_io);
        }
    }

    bool Start(const std::vector<char>& sniff, std::wstring* err)
    {
        // FFmpeg's warnings about a stream's quirks (a missing Xing header,
        // timestamps it could not adjust) are about streams that play fine,
        // and there is nobody reading stderr to tell. Errors still get through.
        static std::once_flag quiet;
        std::call_once(quiet, [] { if (av_log_get_level() > AV_LOG_ERROR) av_log_set_level(AV_LOG_ERROR); });

        m_sniff = sniff;

        const int ioSize = 16384;
        unsigned char* ioBuf = static_cast<unsigned char*>(av_malloc(ioSize));
        if (!ioBuf) { if (err) *err = L"Out of memory."; return false; }
        m_io = avio_alloc_context(ioBuf, ioSize, 0, this, &FfDecoder::IoRead,
                                  nullptr, nullptr);
        if (!m_io) { av_free(ioBuf); if (err) *err = L"Out of memory."; return false; }
        m_io->seekable = 0;    // a stream, not a file

        m_fmt = avformat_alloc_context();
        if (!m_fmt) { if (err) *err = L"Out of memory."; return false; }
        m_fmt->pb = m_io;
        m_fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        // Enough to recognise anything and to find a first frame, without
        // sitting on a slow stream for seconds before it starts to play.
        m_fmt->probesize = 256 * 1024;
        m_fmt->max_analyze_duration = 2 * AV_TIME_BASE;

        int rc = avformat_open_input(&m_fmt, nullptr, nullptr, nullptr);
        if (rc < 0)
        {
            m_fmt = nullptr;   // freed by the failed open
            if (err) *err = FormatW(
                L"That stream is in no format FFmpeg recognises (%s). The address "
                L"may be a web page rather than the stream itself.", AvText(rc).c_str());
            return false;
        }
        rc = avformat_find_stream_info(m_fmt, nullptr);
        if (rc < 0)
        {
            if (err) *err = FormatW(L"The stream could not be read (%s).", AvText(rc).c_str());
            return false;
        }

        const AVCodec* codec = nullptr;
        m_stream = av_find_best_stream(m_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
        if (m_stream < 0 || !codec)
        {
            if (err) *err = (m_stream == AVERROR_DECODER_NOT_FOUND)
                ? std::wstring(L"This system's FFmpeg has no decoder for that stream's format.")
                : std::wstring(L"That stream has no audio in it.");
            return false;
        }
        // Everything else in the container is dropped at the demuxer.
        for (unsigned i = 0; i < m_fmt->nb_streams; ++i)
            if ((int)i != m_stream) m_fmt->streams[i]->discard = AVDISCARD_ALL;

        m_dec = avcodec_alloc_context3(codec);
        if (!m_dec ||
            avcodec_parameters_to_context(m_dec, m_fmt->streams[m_stream]->codecpar) < 0 ||
            (rc = avcodec_open2(m_dec, codec, nullptr)) < 0)
        {
            if (err) *err = FormatW(L"The %hs decoder would not start.", codec->name);
            return false;
        }

        m_frame = av_frame_alloc();
        m_pkt = av_packet_alloc();
        if (!m_frame || !m_pkt) { if (err) *err = L"Out of memory."; return false; }
        return true;
    }

    int Read(std::vector<float>& out) override
    {
        out.clear();

        // Anything the decoder already holds goes first: one packet can make
        // more than one frame.
        int rc = avcodec_receive_frame(m_dec, m_frame);
        if (rc >= 0) return Convert(out);
        if (rc == AVERROR_EOF) return kEnded;

        rc = av_read_frame(m_fmt, m_pkt);
        if (rc == AVERROR(EAGAIN)) return kNothingYet;
        if (rc == AVERROR_EOF)
        {
            // The connection ended. A live source has dropped, a file has
            // finished; either way the caller decides whether to go again.
            return kEnded;
        }
        if (rc < 0) return kFailed;

        if (m_pkt->stream_index == m_stream)
        {
            rc = avcodec_send_packet(m_dec, m_pkt);
            // A damaged packet is a gap in the stream, not the end of it.
            if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_INVALIDDATA)
            {
                av_packet_unref(m_pkt);
                return kFailed;
            }
        }
        av_packet_unref(m_pkt);

        rc = avcodec_receive_frame(m_dec, m_frame);
        if (rc >= 0) return Convert(out);
        return kNothingYet;
    }

private:
    static int IoRead(void* opaque, uint8_t* buf, int size)
    {
        FfDecoder* me = static_cast<FfDecoder*>(opaque);
        if (me->m_sniffAt < me->m_sniff.size())
        {
            const size_t take = std::min(me->m_sniff.size() - me->m_sniffAt, (size_t)size);
            memcpy(buf, me->m_sniff.data() + me->m_sniffAt, take);
            me->m_sniffAt += take;
            return (int)take;
        }
        const int got = me->m_http->Read(buf, size);
        if (got == 0) return AVERROR_EOF;
        if (got < 0) return AVERROR(EIO);
        return got;
    }

    // One decoded frame, whatever its sample format, to stereo at the session
    // rate. libswresample only changes the sample format here (to planar
    // float); the rest is the shared fold and Converter.
    int Convert(std::vector<float>& out)
    {
        const int channels = m_frame->ch_layout.nb_channels;
        const int frames = m_frame->nb_samples;
        if (channels <= 0 || frames <= 0 || m_frame->sample_rate <= 0)
        {
            av_frame_unref(m_frame);
            return kNothingYet;
        }

        // Rebuilt when the format changes, which a stream is entitled to do
        // between programmes.
        if (!m_swr || m_swrFmt != m_frame->format || m_swrChannels != channels ||
            m_swrRate != m_frame->sample_rate)
        {
            if (m_swr) swr_free(&m_swr);
            if (swr_alloc_set_opts2(&m_swr, &m_frame->ch_layout, AV_SAMPLE_FMT_FLTP,
                                    m_frame->sample_rate, &m_frame->ch_layout,
                                    (AVSampleFormat)m_frame->format,
                                    m_frame->sample_rate, 0, nullptr) < 0 ||
                swr_init(m_swr) < 0)
            {
                av_frame_unref(m_frame);
                return kFailed;
            }
            m_swrFmt = m_frame->format;
            m_swrChannels = channels;
            m_swrRate = m_frame->sample_rate;
        }

        m_planes.resize((size_t)channels);
        m_planePtrs.resize((size_t)channels);
        for (int c = 0; c < channels; ++c)
        {
            m_planes[(size_t)c].resize((size_t)frames);
            m_planePtrs[(size_t)c] = m_planes[(size_t)c].data();
        }
        const int got = swr_convert(m_swr, reinterpret_cast<uint8_t**>(m_planePtrs.data()),
                                    frames, const_cast<const uint8_t**>(m_frame->extended_data),
                                    frames);
        const int rate = m_frame->sample_rate;
        av_frame_unref(m_frame);
        if (got <= 0) return kNothingYet;

        FoldToStereo(m_planePtrs.data(), channels, (size_t)got, m_stereo);
        m_conv.Prepare(rate, m_rateOut);
        m_conv.Run(m_stereo.data(), (size_t)got, out);
        return (int)(out.size() / kChannels);
    }

    static std::wstring AvText(int code)
    {
        char buf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(code, buf, sizeof(buf));
        return FromUtf8(buf);
    }

    HttpSource* m_http;
    int m_rateOut;
    std::vector<char> m_sniff;
    size_t m_sniffAt = 0;

    AVIOContext* m_io = nullptr;
    AVFormatContext* m_fmt = nullptr;
    AVCodecContext* m_dec = nullptr;
    int m_stream = -1;
    AVFrame* m_frame = nullptr;
    AVPacket* m_pkt = nullptr;

    SwrContext* m_swr = nullptr;
    int m_swrFmt = -1, m_swrChannels = 0, m_swrRate = 0;
    std::vector<std::vector<float>> m_planes;
    std::vector<float*> m_planePtrs;
    std::vector<float> m_stereo;
    Converter m_conv;
};

// ---------------------------------------------------------------------------

class StreamCapture : public CaptureSource
{
public:
    StreamCapture(std::wstring url, int bufferMs, bool reconnect, int retrySeconds, int rate)
        : CaptureSource(rate, bufferMs), m_url(std::move(url)),
          m_reconnect(reconnect), m_retry(retrySeconds < 1 ? 1 : retrySeconds) {}

    ~StreamCapture() override { Stop(); }

    bool Start(std::wstring* err) override
    {
        m_stop = false;
        m_ready = false;
        m_initOk = false;
        m_initErr.clear();
        m_thread = std::thread([this] { ThreadMain(); });

        // Opening a network stream is not instant, and a session that says it
        // is running should be running. Wait, but not indefinitely.
        bool ok = false;
        std::wstring why;
        {
            std::unique_lock<std::mutex> g(m_readyLock);
            m_readyCv.wait_for(g, std::chrono::seconds(15), [this] { return m_ready; });
            ok = m_initOk;
            why = m_initErr;
        }
        if (!ok)
        {
            if (err) *err = why.empty()
                ? FormatW(L"%s did not answer within fifteen seconds.", m_url.c_str())
                : why;
            Stop();
            return false;
        }
        return true;
    }

    void Stop() override
    {
        m_stop = true;
        if (m_thread.joinable()) m_thread.join();
    }

private:
    void ThreadMain()
    {
        m_ring.PrimeSilence(m_prime);

        bool first = true;
        while (!m_stop.load())
        {
            std::wstring err;
            HttpSource http(&m_stop);
            std::unique_ptr<Decoder> dec = Connect(http, &err);

            if (first)
            {
                // Only the first attempt decides whether the session starts.
                Answer(dec != nullptr, err);
                first = false;
                if (!dec && !m_reconnect) break;
            }
            else if (!dec)
            {
                LogError(FormatW(L"%s could not be reached: %s", m_url.c_str(),
                                 err.empty() ? L"no reason given." : err.c_str()));
            }

            if (dec) Pump(*dec);
            if (m_stop.load() || !m_reconnect) break;

            if (!SleepUnlessStopped(m_stop, m_retry * 1000)) break;
        }

        if (first) Answer(false, std::wstring());   // stopped before it could try
    }

    void Answer(bool ok, const std::wstring& err)
    {
        {
            std::lock_guard<std::mutex> g(m_readyLock);
            m_initOk = ok;
            m_initErr = err;
            m_ready = true;
        }
        m_readyCv.notify_all();
    }

    // Reads the first bytes and picks the decoder from what is actually there.
    std::unique_ptr<Decoder> Connect(HttpSource& http, std::wstring* err)
    {
        if (!http.Open(m_url, err)) return nullptr;

        std::vector<char> sniff;
        sniff.reserve(4096);
        char buf[1024];
        while (sniff.size() < 64)
        {
            int got = http.Read(buf, sizeof(buf));
            if (got <= 0) break;
            sniff.insert(sniff.end(), buf, buf + got);
        }

        const bool ogg = sniff.size() >= 4 && memcmp(sniff.data(), "OggS", 4) == 0;
        if (ogg)
        {
            // The codec is named in the first page: Vorbis identifies itself
            // with a 0x01 packet type, Opus with "OpusHead".
            const bool opus = sniff.end() !=
                std::search(sniff.begin(), sniff.end(),
                            "OpusHead", "OpusHead" + 8);
            if (opus)
            {
                std::unique_ptr<OpusDecoder> d(new OpusDecoder(&http, m_rate));
                if (!d->Start(sniff, err)) return nullptr;
                return std::unique_ptr<Decoder>(d.release());
            }
            std::unique_ptr<VorbisDecoder> d(new VorbisDecoder(&http, m_rate));
            if (!d->Start(sniff, err)) return nullptr;
            return std::unique_ptr<Decoder>(d.release());
        }

        // Not Ogg, so FFmpeg can have it, on the same connection.
        if (sniff.empty())
        {
            if (err) *err = L"The stream ended before any audio arrived.";
            return nullptr;
        }
        std::unique_ptr<FfDecoder> d(new FfDecoder(&http, m_rate));
        if (!d->Start(sniff, err)) return nullptr;
        return std::unique_ptr<Decoder>(d.release());
    }

    void Pump(Decoder& dec)
    {
        std::vector<float> out;
        while (!m_stop.load())
        {
            int frames = dec.Read(out);
            if (frames == kFailed || frames == kEnded) return;   // caller reconnects
            if (frames == kNothingYet) continue;   // the reads block; no need to sleep

            NotePacket((unsigned)frames);

            // A live stream paces itself, but a file over HTTP arrives as fast
            // as the link allows and would fill the ring in seconds. So it is
            // written a slice at a time, waiting for the mixer to take what is
            // already there.
            //
            // Waiting at the working depth rather than the ceiling matters: at
            // the ceiling, every burst that reaches it is discarded before the
            // throttle ever engages. Slicing matters for the same reason - a
            // decoder can hand back a whole second at once, which is more than
            // the headroom, and the wait between whole buffers would be too
            // late to help.
            const size_t slice = m_prime / 4 ? m_prime / 4 : 1;
            size_t at = 0;
            while (at < (size_t)frames && !m_stop.load())
            {
                while (!m_stop.load() && m_ring.Count() > m_prime) SleepMs(10);
                if (m_stop.load()) return;

                size_t take = (size_t)frames - at;
                if (take > slice) take = slice;
                m_ring.Write(out.data() + at * kChannels, take);
                at += take;
            }
        }
    }

    std::wstring m_url;
    bool m_reconnect;
    int m_retry;
    std::mutex m_readyLock;
    std::condition_variable m_readyCv;
    bool m_ready = false;
    bool m_initOk = false;
    std::wstring m_initErr;
};

}   // namespace

std::unique_ptr<CaptureSource> MakeStreamCapture(const std::wstring& url, int bufferMs,
                                                 bool reconnect, int retrySeconds,
                                                 int rate)
{
    if (bufferMs < 200) bufferMs = 200;
    if (bufferMs > 10000) bufferMs = 10000;
    return std::unique_ptr<CaptureSource>(
        new StreamCapture(url, bufferMs, reconnect, retrySeconds, rate));
}
