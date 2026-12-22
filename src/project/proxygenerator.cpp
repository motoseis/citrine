/***

    Olive - Non-Linear Video Editor
    Copyright (C) 2019  Olive Team

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

***/

#include "proxygenerator.h"

#include "core/path.h"
#include "global/config.h"
#include "project/footage.h"
#include "project/previewgenerator.h"
#include "ui/mainwindow.h"
#include "ui/mediaiconservice.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStatusBar>
#include <QtMath>

#include <QDebug>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

constexpr double kProxySizeMultipliers[] = {1.0, 0.5, 0.25, 0.125, 0.0625};

ProxyGenerator::ProxyGenerator() = default;

QString proxy_status_text(const Footage* footage) {
  if (!footage->proxy_path.isEmpty()) {
    const QFileInfo info(footage->proxy_path);
    if (!info.exists()) return QObject::tr("Proxy file missing");

    QStringList parts;
    // proxy_path_for() ends the name with "_<codec>_<hash>.mov"
    static const QRegularExpression codec_pattern(QStringLiteral("_(prores|h264)_[0-9a-f]{8}\\.mov$"));
    const QRegularExpressionMatch match = codec_pattern.match(info.fileName());
    if (match.hasMatch()) parts << (match.captured(1) == QLatin1String("h264") ? QStringLiteral("H.264")
                                                                              : QStringLiteral("ProRes"));
    if (!footage->proxy_method.isEmpty()) parts << footage->proxy_method;
    parts << QLocale().formattedDataSize(info.size());
    return parts.join(QStringLiteral(", "));
  }
  if (footage->proxy) return QObject::tr("Generating...");
  return QObject::tr("None");
}

int effective_proxy_engine() {
  const int chosen = amber::CurrentConfig.proxy_engine;
  if (chosen == PROXY_ENGINE_BUILTIN || chosen == PROXY_ENGINE_FFMPEG) return chosen;
  return QStandardPaths::findExecutable("ffmpeg").isEmpty() ? PROXY_ENGINE_BUILTIN : PROXY_ENGINE_FFMPEG;
}

// Chooses the hardware surface format asked for in ctx->opaque (VAAPI or CUDA) when the decoder offers it. Otherwise
// returns the first software format so decoding still proceeds in software.
static enum AVPixelFormat pick_hw_format(AVCodecContext* ctx, const enum AVPixelFormat* formats) {
  const auto wanted = static_cast<enum AVPixelFormat>(reinterpret_cast<intptr_t>(ctx->opaque));
  for (const enum AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; f++) {
    if (*f == wanted) return *f;
  }
  return formats[0];
}

// Opens a decoder. With hw_device set, decoded frames stay in that device's memory (VAAPI or CUDA surfaces). Otherwise
// libavcodec decodes in software on all cores.
static AVCodecContext* open_decoder(const AVCodecParameters* par, const AVCodec* codec,
                                    AVBufferRef* hw_device = nullptr, AVPixelFormat hw_format = AV_PIX_FMT_NONE) {
  if (codec == nullptr) return nullptr;

  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  if (ctx == nullptr) return nullptr;

  avcodec_parameters_to_context(ctx, par);
  if (hw_device != nullptr) {
    ctx->hw_device_ctx = av_buffer_ref(hw_device);
    ctx->opaque = reinterpret_cast<void*>(static_cast<intptr_t>(hw_format));
    ctx->get_format = pick_hw_format;
  } else {
    // libavcodec decodes on a single thread unless asked otherwise. Software decoding is the bottleneck for proxies,
    // so let it use all cores.
    ctx->thread_count = 0;
    ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
  }

  if (avcodec_open2(ctx, codec, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return nullptr;
  }
  return ctx;
}

// GPU downscaler for VAAPI or CUDA frames. Scaling before the copy to system memory means only the proxy-sized frame
// crosses the bus, which is much cheaper than copying the full-resolution source frame and scaling it on the CPU.
struct HwScaler {
  AVFilterGraph* graph = nullptr;
  AVFilterContext* src = nullptr;
  AVFilterContext* sink = nullptr;
  bool failed = false;
};

static bool build_hw_scaler(AVCodecContext* dec_ctx, const AVFrame* first_frame, int out_w, int out_h,
                            HwScaler& scaler) {
  scaler.graph = avfilter_graph_alloc();
  if (scaler.graph == nullptr) return false;

  // The buffer source must have the decoder's hardware frame pool attached before it is initialised
  scaler.src = avfilter_graph_alloc_filter(scaler.graph, avfilter_get_by_name("buffer"), "in");
  AVBufferSrcParameters* par = av_buffersrc_parameters_alloc();
  par->format = static_cast<AVPixelFormat>(first_frame->format);
  par->hw_frames_ctx = av_buffer_ref(dec_ctx->hw_frames_ctx);
  par->width = dec_ctx->width;
  par->height = dec_ctx->height;
  par->time_base = AVRational{1, 1000};
  par->sample_aspect_ratio = dec_ctx->sample_aspect_ratio;
  // Declare the color properties of the frames that will be fed in. A mismatch makes the filter graph warn on every
  // frame and may shift the colors of the proxy.
#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(10, 0, 0)
  // Older libavfilter headers (FFmpeg 6.x, as in Ubuntu 24.04) do not have these fields
  par->color_space = first_frame->colorspace;
  par->color_range = first_frame->color_range;
#endif
  av_buffersrc_parameters_set(scaler.src, par);
  av_free(par);
  if (scaler.src == nullptr || avfilter_init_str(scaler.src, nullptr) < 0) return false;

  const char* scale_filter = first_frame->format == AV_PIX_FMT_CUDA ? "scale_cuda" : "scale_vaapi";
  AVFilterContext* scale = nullptr;
  QByteArray scale_args = QString("w=%1:h=%2:format=nv12").arg(out_w).arg(out_h).toUtf8();
  if (avfilter_graph_create_filter(&scale, avfilter_get_by_name(scale_filter), "scale", scale_args.constData(), nullptr,
                                   scaler.graph) < 0) {
    return false;
  }
  if (avfilter_graph_create_filter(&scaler.sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr,
                                   scaler.graph) < 0) {
    return false;
  }
  if (avfilter_link(scaler.src, 0, scale, 0) < 0 || avfilter_link(scale, 0, scaler.sink, 0) < 0) return false;
  return avfilter_graph_config(scaler.graph, nullptr) >= 0;
}

// Proxies are named after the source file, the codec, and a short hash of its full path. The hash keeps same-named
// clips from different folders apart, and the codec keeps a ProRes proxy and an H.264 proxy of the same clip from
// overwriting each other while the app may still have one open.
static QString proxy_path_for(const Footage* footage, int codec) {
  QByteArray hash = QCryptographicHash::hash(footage->url.toUtf8(), QCryptographicHash::Md5).toHex().left(8);
  const QString codec_name = codec == PROXY_CODEC_H264 ? "h264" : "prores";
  QString name = QFileInfo(footage->url).baseName() + "_" + codec_name + "_" + QString::fromLatin1(hash) + ".mov";
  return QDir(QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)).filePath("Proxy")).filePath(name);
}

// A proxy is written under this name and renamed to the final path only once it is complete, so the app never opens a
// file whose index (moov atom) is still missing.
static QString partial_path_for(const QString& path) {
  return path.chopped(4) + ".partial.mov";
}

// Which GPU, if any, the external engine decodes and scales on. Each one gets its own ffmpeg arguments.
enum class GpuBackend { None, Cuda, Vaapi };

static QString gpu_backend_label(GpuBackend gpu) {
  if (gpu == GpuBackend::Cuda) return "NVDEC";
  if (gpu == GpuBackend::Vaapi) return "VAAPI";
  return "";
}

// Builds the ffmpeg arguments for one proxy. With a GPU backend, decoding and scaling stay on the GPU (CUDA or VAAPI),
// and H.264 uses that GPU's encoder (NVENC or VAAPI). Otherwise everything runs on the CPU with libx264.
static QStringList external_proxy_args(const Footage* footage, const FootageStream& video, const QString& output,
                                       double size_multiplier, int codec, GpuBackend gpu) {
  // Even dimensions, because 4:2:0 H.264 needs them
  const int out_w = qMax(2, (qFloor(video.video_width * size_multiplier) / 2) * 2);
  const int out_h = qMax(2, (qFloor(video.video_height * size_multiplier) / 2) * 2);
  const bool h264 = codec == PROXY_CODEC_H264;

  QStringList args = {"-hide_banner", "-nostdin", "-y", "-loglevel", "error", "-nostats", "-progress", "pipe:1"};
  if (gpu == GpuBackend::Cuda) args << "-hwaccel" << "cuda" << "-hwaccel_output_format" << "cuda";
  if (gpu == GpuBackend::Vaapi) args << "-hwaccel" << "vaapi" << "-hwaccel_output_format" << "vaapi";
  args << "-i" << footage->url;
  args << "-map" << QStringLiteral("0:%1").arg(video.file_index) << "-map" << "0:a?";

  QString filter;
  if (gpu == GpuBackend::Cuda) {
    filter = QStringLiteral("scale_cuda=w=%1:h=%2:format=nv12").arg(out_w).arg(out_h);
    if (!h264) filter += QStringLiteral(",hwdownload,format=nv12");
  } else if (gpu == GpuBackend::Vaapi) {
    filter = QStringLiteral("scale_vaapi=w=%1:h=%2:format=nv12").arg(out_w).arg(out_h);
    if (!h264) filter += QStringLiteral(",hwdownload,format=nv12");
  } else {
    filter = QStringLiteral("scale=w=%1:h=%2").arg(out_w).arg(out_h);
    if (h264) filter += QStringLiteral(",format=yuv420p");
  }
  args << "-vf" << filter;

  if (h264 && gpu == GpuBackend::Cuda) {
    args << "-c:v" << "h264_nvenc" << "-preset" << "p4" << "-cq" << "24";
  } else if (h264 && gpu == GpuBackend::Vaapi) {
    // The frames are already in GPU memory from scale_vaapi, so h264_vaapi takes them without a download. The 6M target
    // was chosen by measurement: on a 7 min clip it gave 354 MB, close to the NVENC file (400 MB at -cq 24). An earlier
    // 4.3M target gave 250 MB, and 8M gave 580 MB on a 317 s clip, so the driver's output size is not linear in the
    // target. Fixed QP made files about twice as large, and QVBR is rejected by some drivers.
    args << "-c:v" << "h264_vaapi" << "-rc_mode" << "VBR" << "-b:v" << "6M";
  } else if (h264) {
    args << "-c:v" << "libx264" << "-preset" << "veryfast" << "-crf" << "22";
  } else {
    args << "-c:v" << "prores_ks" << "-profile:v" << "proxy" << "-pix_fmt" << "yuv422p10le";
  }
  if (h264) args << "-g" << "2" << "-bf" << "0";

  args << "-c:a" << "copy" << output;
  return args;
}

bool ProxyGenerator::transcode_external(const ProxyInfo& info) {
  Footage* footage = info.media->to_footage();

  // Image sequences need ffmpeg's start number handling, which is not wired up here
  if (footage->start_number > 0 || footage->video_tracks.isEmpty()) return false;

  const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
  if (ffmpeg.isEmpty()) {
    qWarning() << "Proxy: ffmpeg not found on PATH, using the built-in generator";
    return false;
  }

  const FootageStream& video = footage->video_tracks.first();
  const qint64 total_us = video.stream_duration > 0 ? video.stream_duration : 0;
  const bool h264 = info.codec == PROXY_CODEC_H264;
  const QString partial_path = partial_path_for(info.path);

  // NVIDIA first, then VAAPI, then CPU. A GPU attempt the hardware cannot handle fails quickly, and the next one runs.
  QVector<GpuBackend> attempts;
  if (amber::CurrentConfig.hardware_decoding) attempts << GpuBackend::Cuda << GpuBackend::Vaapi;
  attempts << GpuBackend::None;

  for (GpuBackend gpu : attempts) {
    const QStringList args = external_proxy_args(footage, video, partial_path, info.size_multiplier, info.codec, gpu);
    qInfo() << "Proxy: external" << ffmpeg << args.join(' ');

    QProcess proc;
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start(ffmpeg, args);
    if (!proc.waitForStarted(10000)) {
      qWarning() << "Proxy: could not start ffmpeg";
      continue;
    }

    QByteArray output;
    while (proc.state() != QProcess::NotRunning) {
      if (skip || cancelled) {
        proc.kill();
        break;
      }
      if (proc.waitForReadyRead(100)) output += proc.readAll();
      // -progress reports out_time_us=<microseconds> as the encode advances
      const QList<QByteArray> lines = output.split('\n');
      for (const QByteArray& line : lines) {
        if (line.startsWith("out_time_us=") && total_us > 0) {
          const qlonglong us = line.mid(12).trimmed().toLongLong();
          current_progress = qBound(0.0, double(us) / double(total_us) * 100.0, 100.0);
        }
      }
    }
    proc.waitForFinished(-1);
    output += proc.readAll();

    if (skip || cancelled) {
      QFile::remove(partial_path);
      return true;
    }

    const bool ok = proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0 &&
                    QFileInfo(partial_path).size() > 0;
    if (ok) {
      QFile::remove(info.path);
      if (!QFile::rename(partial_path, info.path)) {
        qWarning() << "Proxy: could not move finished proxy into place" << info.path;
        QFile::remove(partial_path);
        return false;
      }
      footage->proxy = true;
      footage->proxy_path = info.path;
      QString encoder = "ProRes";
      if (h264) {
        if (gpu == GpuBackend::Cuda) {
          encoder = "H.264 NVENC";
        } else if (gpu == GpuBackend::Vaapi) {
          encoder = "H.264 VAAPI";
        } else {
          encoder = "H.264 x264";
        }
      }
      const QString decoder = gpu == GpuBackend::None ? QString() : gpu_backend_label(gpu) + ", ";
      footage->proxy_method = QStringLiteral("External ffmpeg, ") + decoder + encoder;
      qInfo() << "Proxy: external ffmpeg ok" << footage->url << "proxy size"
              << QString::number(QFileInfo(info.path).size() / 1048576.0, 'f', 1) << "MB";
      return true;
    }

    // Keep the last few lines of ffmpeg's output for the log, skipping progress lines
    QStringList messages;
    for (const QByteArray& line : output.split('\n')) {
      if (!line.isEmpty() && !line.contains('=')) messages << QString::fromUtf8(line);
    }
    qWarning() << "Proxy: external ffmpeg failed"
               << (gpu == GpuBackend::None ? "(CPU)" : QString("(") + gpu_backend_label(gpu) + ")")
               << messages.mid(qMax(0, messages.size() - 5));
    QFile::remove(partial_path);
  }

  return false;
}

void ProxyGenerator::transcode(const ProxyInfo& info) {
  Footage* footage = info.media->to_footage();

  current_progress = 0.0;

  QElapsedTimer timer;
  timer.start();
  qInfo() << "Proxy: start" << footage->url << "size"
          << QString::number(QFileInfo(footage->url).size() / 1048576.0, 'f', 1) << "MB";

  if (info.external && transcode_external(info)) {
    current_progress = 100.0;
    qInfo() << "Proxy: end" << footage->url << "took" << QString::number(timer.elapsed() / 1000.0, 'f', 1) << "s";
    return;
  }

  const QString partial_path = partial_path_for(info.path);

  AVDictionary* format_opts = nullptr;
  if (footage->start_number > 0) {
    av_dict_set(&format_opts, "start_number", QString::number(footage->start_number).toUtf8(), 0);
  }

  AVFormatContext* input_fmt_ctx = nullptr;
  int open_ret = avformat_open_input(&input_fmt_ctx, footage->url.toUtf8(), nullptr, &format_opts);
  av_dict_free(&format_opts);
  if (open_ret < 0) {
    qCritical() << "Proxy: could not open input" << footage->url;
    return;
  }

  if (avformat_find_stream_info(input_fmt_ctx, nullptr) < 0) {
    qCritical() << "Proxy: could not find stream info" << footage->url;
    avformat_close_input(&input_fmt_ctx);
    return;
  }

  // Check before creating the output file so audio-only media doesn't leave an empty proxy behind
  bool has_video = false;
  for (unsigned int i = 0; i < input_fmt_ctx->nb_streams; i++) {
    const AVStream* s = input_fmt_ctx->streams[i];
    if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
      has_video = true;
    }
  }
  if (!has_video) {
    qWarning() << "Proxy: no video stream to transcode in" << footage->url;
    avformat_close_input(&input_fmt_ctx);
    return;
  }

  AVFormatContext* output_fmt_ctx = nullptr;
  avformat_alloc_output_context2(&output_fmt_ctx, nullptr, nullptr, partial_path.toUtf8());
  if (output_fmt_ctx == nullptr) {
    qCritical() << "Proxy: could not allocate output context";
    avformat_close_input(&input_fmt_ctx);
    return;
  }

  if (avio_open(&output_fmt_ctx->pb, partial_path.toUtf8(), AVIO_FLAG_WRITE) < 0) {
    qCritical() << "Proxy: could not open output" << partial_path;
    avformat_close_input(&input_fmt_ctx);
    avformat_free_context(output_fmt_ctx);
    return;
  }

  const int nb_streams = int(input_fmt_ctx->nb_streams);

  QVector<AVCodecContext*> input_streams(nb_streams, nullptr);
  QVector<AVCodecContext*> output_streams(nb_streams, nullptr);
  QVector<SwsContext*> sws_contexts(nb_streams, nullptr);

  // Pixel format each scaler was built for. Decoded frames can arrive in a different format than codecpar reports
  // (VAAPI and NVDEC output), so the scaler is rebuilt whenever this changes.
  QVector<int> sws_src_formats(nb_streams, AV_PIX_FMT_NONE);

  // Shared hardware devices for all video streams in this file, created on first use
  AVBufferRef* cuda_device = nullptr;
  bool cuda_failed = false;
  AVBufferRef* vaapi_device = nullptr;
  bool vaapi_failed = false;

  // Decoder that produced the video frames, recorded on the footage for display
  QString decode_method = "Software";
  // Encoder that wrote the proxy, recorded on the footage for display
  QString encode_method = "ProRes";
  const bool use_h264 = info.codec == PROXY_CODEC_H264;

  // Per-stage timing, accumulated across all frames and logged at the end to show where the transcode spends its time
  qint64 decode_ns = 0;
  qint64 transfer_ns = 0;
  qint64 scale_ns = 0;
  qint64 encode_ns = 0;
  qint64 write_ns = 0;
  qint64 frame_count = 0;
  QElapsedTimer stage_timer;

  // Maps an INPUT stream index to its OUTPUT stream index, or -1 if this input stream is dropped entirely (not written
  // to the proxy at all).
  QVector<int> out_index(nb_streams, -1);

  for (int i = 0; i < nb_streams; i++) {
    AVStream* in_stream = input_fmt_ctx->streams[i];
    AVMediaType type = in_stream->codecpar->codec_type;

    // Keep only video and audio: some cameras (DJI included) embed proprietary metadata/timecode tracks the mov muxer
    // can't write, which corrupts the whole output file's header.
    if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) continue;

    // Embedded cover art (e.g. DJI's MJPEG preview image) is a still picture, not video content.
    if (type == AVMEDIA_TYPE_VIDEO && (in_stream->disposition & AV_DISPOSITION_ATTACHED_PIC)) continue;

    if (type == AVMEDIA_TYPE_AUDIO) {
      // Audio passthrough. Clear codec_tag so the muxer assigns the right tag for THIS container rather than carrying
      // over one that may be invalid outside the source file's original container.
      AVStream* out_stream = avformat_new_stream(output_fmt_ctx, nullptr);
      out_stream->id = in_stream->id;
      out_index[i] = out_stream->index;
      avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar);
      out_stream->codecpar->codec_tag = 0;
      continue;
    }

    // Decoder choice: NVIDIA CUDA first, then VAAPI, then software. Hardware frames stay on the GPU, so they can be
    // scaled down before being copied to system memory.
    AVCodecContext* dec_ctx = nullptr;
    const AVCodec* decoder = avcodec_find_decoder(in_stream->codecpar->codec_id);
    if (amber::CurrentConfig.hardware_decoding && !cuda_failed) {
      if (cuda_device == nullptr &&
          av_hwdevice_ctx_create(&cuda_device, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0) {
        qWarning() << "Proxy: could not create CUDA device, trying VAAPI";
        cuda_failed = true;
      }
      if (cuda_device != nullptr) {
        dec_ctx = open_decoder(in_stream->codecpar, decoder, cuda_device, AV_PIX_FMT_CUDA);
        if (dec_ctx == nullptr) {
          qWarning() << "Proxy: CUDA cannot decode stream" << i << ", trying VAAPI";
        }
      }
    }
    if (dec_ctx == nullptr && amber::CurrentConfig.hardware_decoding && !vaapi_failed) {
      if (vaapi_device == nullptr &&
          av_hwdevice_ctx_create(&vaapi_device, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) < 0) {
        qWarning() << "Proxy: could not create VAAPI device, falling back to software decoder";
        vaapi_failed = true;
      }
      if (vaapi_device != nullptr) {
        dec_ctx = open_decoder(in_stream->codecpar, decoder, vaapi_device, AV_PIX_FMT_VAAPI);
        if (dec_ctx == nullptr) {
          qWarning() << "Proxy: VAAPI cannot decode stream" << i << ", falling back to software decoder";
        }
      }
    }
    if (dec_ctx == nullptr) {
      dec_ctx = open_decoder(in_stream->codecpar, decoder);
    }
    if (dec_ctx == nullptr) {
      qCritical() << "Proxy: could not open decoder for video stream" << i;
      skip = true;
      continue;
    }

    auto open_encoder = [&](const AVCodec* codec) -> AVCodecContext* {
      if (codec == nullptr) return nullptr;

      AVCodecContext* ctx = avcodec_alloc_context3(codec);
      if (ctx == nullptr) return nullptr;

      ctx->codec_type = AVMEDIA_TYPE_VIDEO;
      ctx->codec_id = codec->id;
      AVDictionary* opts = nullptr;
      if (use_h264) {
        // A GOP of 2 keeps every seek within one frame of a keyframe, and no B-frames keeps decoding simple. NVENC
        // takes NV12 frames; libx264 takes YUV420P.
        const bool nvenc = QByteArray(codec->name) == "h264_nvenc";
        ctx->pix_fmt = nvenc ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        ctx->gop_size = 2;
        ctx->max_b_frames = 0;
        if (nvenc) {
          av_dict_set(&opts, "preset", "p4", 0);
          av_dict_set(&opts, "cq", "24", 0);
        } else {
          av_dict_set(&opts, "preset", "veryfast", 0);
          av_dict_set(&opts, "crf", "22", 0);
        }
      } else {
        ctx->profile = AV_PROFILE_PRORES_PROXY;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 0, 0)
        const enum AVPixelFormat* pix_fmts = nullptr;
        int num_pix_fmts = 0;
        avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, (const void**)&pix_fmts,
                                     &num_pix_fmts);
        ctx->pix_fmt = (pix_fmts && num_pix_fmts > 0) ? pix_fmts[0] : AV_PIX_FMT_YUV422P;
#else
        ctx->pix_fmt = codec->pix_fmts ? codec->pix_fmts[0] : AV_PIX_FMT_YUV422P;
#endif
      }

      ctx->width = qFloor(dec_ctx->width * info.size_multiplier);
      ctx->height = qFloor(dec_ctx->height * info.size_multiplier);
      ctx->sample_aspect_ratio = dec_ctx->sample_aspect_ratio;
      ctx->framerate = dec_ctx->framerate;
      ctx->time_base = in_stream->time_base;

      if (output_fmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) {
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
      }

      av_dict_set(&opts, "threads", "auto", 0);
      int ret = avcodec_open2(ctx, codec, &opts);
      av_dict_free(&opts);
      if (ret < 0) {
        avcodec_free_context(&ctx);
        return nullptr;
      }
      return ctx;
    };

    AVCodecContext* enc_ctx = nullptr;
    if (use_h264) {
      // NVENC runs on the GPU, the same as the decode above. Without an NVIDIA GPU, libx264 does the encoding on the
      // CPU.
      enc_ctx = open_encoder(avcodec_find_encoder_by_name("h264_nvenc"));
      if (enc_ctx != nullptr) {
        encode_method = "H.264 NVENC";
      } else {
        qWarning() << "Proxy: h264_nvenc unavailable, encoding H.264 with libx264";
        enc_ctx = open_encoder(avcodec_find_encoder_by_name("libx264"));
        encode_method = "H.264 x264";
      }
    } else {
      enc_ctx = open_encoder(avcodec_find_encoder(AV_CODEC_ID_PRORES));
    }
    if (enc_ctx == nullptr) {
      qCritical() << "Proxy: could not open encoder";
      avcodec_free_context(&dec_ctx);
      skip = true;
      continue;
    }

    AVStream* out_stream = avformat_new_stream(output_fmt_ctx, nullptr);
    out_stream->id = in_stream->id;
    out_stream->time_base = in_stream->time_base;
    out_index[i] = out_stream->index;
    avcodec_parameters_from_context(out_stream->codecpar, enc_ctx);

    input_streams[i] = dec_ctx;
    output_streams[i] = enc_ctx;
  }

  if (avformat_write_header(output_fmt_ctx, nullptr) < 0) {
    qCritical() << "Proxy: could not write header";
    skip = true;
  }

  AVPacket* packet = av_packet_alloc();
  AVFrame* dec_frame = av_frame_alloc();
  AVFrame* sw_frame = av_frame_alloc();
  AVFrame* enc_frame = av_frame_alloc();
  AVFrame* gpu_frame = av_frame_alloc();
  QVector<HwScaler> scalers(nb_streams);

  int64_t total_duration = input_fmt_ctx->duration > 0 ? input_fmt_ctx->duration : 1;

  // Timestamp the next decoded frame gets when the decoder doesn't provide one, per stream
  QVector<int64_t> next_frame_pts(nb_streams, 0);

  // Diagnostic: set CITRINE_PROXY_DECODE_ONLY=1 to decode frames and discard them, which isolates decoder cost from
  // the download, scale and encode stages. The resulting proxy is not playable.
  const bool decode_only = qEnvironmentVariableIsSet("CITRINE_PROXY_DECODE_ONLY");

  // Experiment: set CITRINE_PROXY_HWFRAME_MAP=1 to map the scaled VAAPI frame into system memory instead of copying
  // it. Mapping is only used when the driver can do it without a copy; otherwise the copy path runs as before.
  const bool try_hwframe_map = qEnvironmentVariableIsSet("CITRINE_PROXY_HWFRAME_MAP");
  bool hwframe_map_failed = false;

  auto encode_decoded_frames = [&](int stream_index) {
    while (true) {
      stage_timer.restart();
      int recv_ret = avcodec_receive_frame(input_streams.at(stream_index), dec_frame);
      decode_ns += stage_timer.nsecsElapsed();
      if (recv_ret < 0) break;
      frame_count++;

      if (decode_only) {
        av_frame_unref(dec_frame);
        continue;
      }

      AVFrame* src_frame = dec_frame;

      // Some decoders (VAAPI here) return frames with no timestamp, which leaves the encoder without timestamps and
      // the proxy with broken timing. Use the decoder's timestamp when it has one, otherwise continue from the
      // previous frame by one frame duration, the same way FFmpeg's own tools fill in missing timestamps.
      AVStream* in_stream = input_fmt_ctx->streams[stream_index];
      AVRational frame_rate = in_stream->avg_frame_rate.num > 0 ? in_stream->avg_frame_rate : in_stream->r_frame_rate;
      int64_t frame_step = frame_rate.num > 0 ? av_rescale_q(1, av_inv_q(frame_rate), in_stream->time_base) : 1;
      dec_frame->pts = dec_frame->best_effort_timestamp != AV_NOPTS_VALUE ? dec_frame->best_effort_timestamp
                                                                          : next_frame_pts[stream_index];
      next_frame_pts[stream_index] = dec_frame->pts + frame_step;
      // Saved here because handing the frame to the GPU scaler empties it
      const int64_t decoded_pts = dec_frame->pts;

      // Frame timestamps are in the stream's time base but the total duration is in AV_TIME_BASE (microseconds), so
      // convert the timestamp before comparing them
      int64_t pts = dec_frame->best_effort_timestamp;
      if (pts != AV_NOPTS_VALUE) {
        int64_t pts_us = av_rescale_q(pts, input_fmt_ctx->streams[stream_index]->time_base, AV_TIME_BASE_Q);
        current_progress = qBound(0.0, double(pts_us) / double(total_duration) * 100.0, 100.0);
      }

      if (dec_frame->format == AV_PIX_FMT_VAAPI || dec_frame->format == AV_PIX_FMT_CUDA) {
        // VAAPI frames live in GPU memory, so shrink them to proxy size on the GPU and copy only that to system
        // memory
        decode_method = dec_frame->format == AV_PIX_FMT_CUDA ? "NVDEC" : "VAAPI";
        HwScaler& scaler = scalers[stream_index];
        if (scaler.graph == nullptr && !scaler.failed) {
          AVCodecContext* enc = output_streams.at(stream_index);
          scaler.failed = !build_hw_scaler(input_streams.at(stream_index), dec_frame, enc->width, enc->height, scaler);
          if (scaler.failed) {
            avfilter_graph_free(&scaler.graph);
            qWarning() << "Proxy: could not build GPU scaler, copying full-size frames";
          }
        }

        // The GPU scaler empties dec_frame, so it has to be read before scaling
        AVFrame* download_src = dec_frame;
        if (scaler.graph != nullptr) {
          stage_timer.restart();
          bool scaled = av_buffersrc_add_frame(scaler.src, dec_frame) >= 0 &&
                        av_buffersink_get_frame(scaler.sink, gpu_frame) >= 0;
          scale_ns += stage_timer.nsecsElapsed();
          if (!scaled) {
            qCritical() << "Proxy: GPU scaling failed";
            av_frame_unref(dec_frame);
            skip = true;
            break;
          }
          download_src = gpu_frame;
        }

        stage_timer.restart();
        int transfer_ret = -1;
        if (try_hwframe_map && !hwframe_map_failed) {
          sw_frame->format = reinterpret_cast<AVHWFramesContext*>(download_src->hw_frames_ctx->data)->sw_format;
          sw_frame->width = download_src->width;
          sw_frame->height = download_src->height;
          // AV_HWFRAME_MAP_DIRECT makes the call fail instead of silently copying, so a success means no copy happened
          transfer_ret = av_hwframe_map(sw_frame, download_src, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
          if (transfer_ret < 0) {
            hwframe_map_failed = true;
            qWarning() << "Proxy: av_hwframe_map without copy failed (" << transfer_ret
                       << "), falling back to copying frames";
            av_frame_unref(sw_frame);
          }
        }
        if (transfer_ret < 0) {
          transfer_ret = av_hwframe_transfer_data(sw_frame, download_src, 0);
        }
        transfer_ns += stage_timer.nsecsElapsed();
        if (transfer_ret < 0) {
          qCritical() << "Proxy: could not transfer VAAPI frame to system memory";
          av_frame_unref(gpu_frame);
          av_frame_unref(dec_frame);
          skip = true;
          break;
        }
        av_frame_copy_props(sw_frame, download_src);
        av_frame_unref(gpu_frame);
        sw_frame->pts = decoded_pts;
        src_frame = sw_frame;
      }

      AVCodecContext* enc = output_streams.at(stream_index);
      AVFrame* frame_to_encode = src_frame;

      bool convert =
          (src_frame->format != enc->pix_fmt || src_frame->width != enc->width || src_frame->height != enc->height);
      if (convert) {
        if (sws_contexts.at(stream_index) == nullptr || sws_src_formats.at(stream_index) != src_frame->format) {
          sws_freeContext(sws_contexts[stream_index]);
          sws_contexts[stream_index] =
              sws_getContext(src_frame->width, src_frame->height, static_cast<AVPixelFormat>(src_frame->format),
                             enc->width, enc->height, enc->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
          sws_src_formats[stream_index] = src_frame->format;
          if (sws_contexts.at(stream_index) == nullptr) {
            qCritical() << "Proxy: could not create scaler for decoded frame format" << src_frame->format;
            av_frame_unref(sw_frame);
            av_frame_unref(dec_frame);
            skip = true;
            break;
          }
        }

        enc_frame->width = enc->width;
        enc_frame->height = enc->height;
        enc_frame->format = enc->pix_fmt;
        av_frame_get_buffer(enc_frame, 32);

        stage_timer.restart();
        sws_scale(sws_contexts.at(stream_index), src_frame->data, src_frame->linesize, 0, src_frame->height,
                  enc_frame->data, enc_frame->linesize);
        scale_ns += stage_timer.nsecsElapsed();
        enc_frame->pts = src_frame->pts;
        frame_to_encode = enc_frame;
      }

      stage_timer.restart();
      avcodec_send_frame(enc, frame_to_encode);
      encode_ns += stage_timer.nsecsElapsed();

      if (convert) {
        av_frame_unref(enc_frame);
      }
      if (src_frame == sw_frame) {
        av_frame_unref(sw_frame);
      }
      av_frame_unref(dec_frame);

      AVPacket* out_pkt = av_packet_alloc();
      while (true) {
        stage_timer.restart();
        int packet_ret = avcodec_receive_packet(output_streams.at(stream_index), out_pkt);
        encode_ns += stage_timer.nsecsElapsed();
        if (packet_ret < 0) break;

        out_pkt->stream_index = out_index[stream_index];
        av_packet_rescale_ts(out_pkt, output_streams.at(stream_index)->time_base,
                             output_fmt_ctx->streams[out_index[stream_index]]->time_base);
        stage_timer.restart();
        av_interleaved_write_frame(output_fmt_ctx, out_pkt);
        write_ns += stage_timer.nsecsElapsed();
        av_packet_unref(out_pkt);
      }
      av_packet_free(&out_pkt);
    }
  };

  while (!skip && av_read_frame(input_fmt_ctx, packet) >= 0) {
    int stream_index = packet->stream_index;

    if (out_index[stream_index] < 0) {
      av_packet_unref(packet);
      continue;
    }

    if (input_streams.at(stream_index) == nullptr) {
      // Audio passthrough
      av_packet_rescale_ts(packet, input_fmt_ctx->streams[stream_index]->time_base,
                           output_fmt_ctx->streams[out_index[stream_index]]->time_base);
      packet->stream_index = out_index[stream_index];
      packet->pos = -1;
      av_interleaved_write_frame(output_fmt_ctx, packet);
      av_packet_unref(packet);
      continue;
    }

    stage_timer.restart();
    avcodec_send_packet(input_streams.at(stream_index), packet);
    decode_ns += stage_timer.nsecsElapsed();
    av_packet_unref(packet);

    encode_decoded_frames(stream_index);

    if (skip) break;
  }

  if (!skip) {
    for (int i = 0; i < nb_streams; i++) {
      if (input_streams.at(i) == nullptr) continue;
      avcodec_send_packet(input_streams.at(i), nullptr);
      encode_decoded_frames(i);
    }
  }

  bool success = false;
  if (!skip) {
    for (int i = 0; i < nb_streams; i++) {
      if (output_streams.at(i) == nullptr || out_index[i] < 0) continue;

      avcodec_send_frame(output_streams.at(i), nullptr);
      AVPacket* out_pkt = av_packet_alloc();
      while (avcodec_receive_packet(output_streams.at(i), out_pkt) >= 0) {
        out_pkt->stream_index = out_index[i];
        av_packet_rescale_ts(out_pkt, output_streams.at(i)->time_base,
                             output_fmt_ctx->streams[out_index[i]]->time_base);
        av_interleaved_write_frame(output_fmt_ctx, out_pkt);
        av_packet_unref(out_pkt);
      }
      av_packet_free(&out_pkt);
    }
    av_write_trailer(output_fmt_ctx);
    success = true;
  }

  av_packet_free(&packet);
  av_frame_free(&dec_frame);
  av_frame_free(&sw_frame);
  av_frame_free(&enc_frame);
  av_frame_free(&gpu_frame);
  // Graphs hold references to the decoder's frame pool, so free them before the decoders' device goes away
  for (HwScaler& scaler : scalers) {
    avfilter_graph_free(&scaler.graph);
  }

  for (int i = 0; i < nb_streams; i++) {
    if (input_streams.at(i)) avcodec_free_context(&input_streams[i]);
    if (output_streams.at(i)) avcodec_free_context(&output_streams[i]);
    if (sws_contexts.at(i)) sws_freeContext(sws_contexts.at(i));
  }
  // decoder contexts hold their own references to the device, so it can be released once they are freed
  av_buffer_unref(&cuda_device);
  av_buffer_unref(&vaapi_device);

  avio_closep(&output_fmt_ctx->pb);
  avformat_free_context(output_fmt_ctx);
  avformat_close_input(&input_fmt_ctx);

  // Only a finished, closed file is moved into place
  if (success) {
    QFile::remove(info.path);
    success = QFile::rename(partial_path, info.path);
    if (success) {
      footage->proxy = true;
      footage->proxy_path = info.path;
      footage->proxy_method = decode_method + ", " + encode_method;
    } else {
      qCritical() << "Proxy: could not move finished proxy into place" << info.path;
    }
  }
  if (!success) QFile::remove(partial_path);

  qInfo() << "Proxy: end" << footage->url << (success ? "ok" : "failed") << "took"
          << QString::number(timer.elapsed() / 1000.0, 'f', 1) << "s, proxy size"
          << QString::number(QFileInfo(info.path).size() / 1048576.0, 'f', 1) << "MB";

  // Stage times are summed across frames, so they can add up to more than the wall-clock time when threads overlap
  auto ms = [](qint64 ns) { return QString::number(ns / 1e6, 'f', 0); };
  qInfo() << "Proxy: timing" << footage->url << "decoder" << decode_method << "frames" << frame_count << "decode"
          << ms(decode_ns) << "ms, hw transfer" << ms(transfer_ns) << "ms, scale" << ms(scale_ns) << "ms, encode"
          << ms(encode_ns) << "ms, write" << ms(write_ns) << "ms";

  current_progress = 100.0;
}

void ProxyGenerator::run() {
  while (true) {
    ProxyInfo info;
    {
      QMutexLocker lock(&mutex);

      // wait for queue() to add work, or cancel() to stop the thread
      while (proxy_queue.isEmpty() && !cancelled) {
        waitCond.wait(&mutex);
      }
      if (cancelled) break;

      info = proxy_queue.first();
      skip = false;
    }

    QFileInfo(info.path).dir().mkpath(".");

    transcode(info);

    Footage* footage = info.media->to_footage();

    bool queued_again = false;
    {
      QMutexLocker lock(&mutex);
      proxy_queue.removeFirst();
      for (const ProxyInfo& queued : proxy_queue) {
        if (queued.media == info.media) queued_again = true;
      }
    }

    // a newer request for this footage is still queued and owns the proxy state
    if (!queued_again && footage->proxy_path.isEmpty()) footage->proxy = false;

    amber::media_icon_service->SetMediaIcon(info.media,
                                            footage->video_tracks.isEmpty() ? ICON_TYPE_AUDIO : ICON_TYPE_VIDEO);

    if (cancelled) break;
  }
}

void ProxyGenerator::queue_media(Media* media, bool force) {
  Footage* footage = media->to_footage();

  // A proxy from an earlier session has the same name as before (see proxy_path_for), but the path is only remembered in
  // saved projects. Adopt the file on disk instead of making it again. footage->proxy with no path means a proxy is
  // already being made, so it is left alone.
  if (!force && footage->proxy_path.isEmpty() && !footage->proxy) {
    const int codec = amber::CurrentConfig.proxy_codec == PROXY_CODEC_H264 ? PROXY_CODEC_H264 : PROXY_CODEC_PRORES;
    const QString existing = proxy_path_for(footage, codec);
    if (QFileInfo::exists(existing)) {
      footage->proxy = true;
      footage->proxy_path = existing;
      return;
    }
  }

  bool has_proxy = !footage->proxy_path.isEmpty() && QFileInfo::exists(footage->proxy_path);
  bool in_progress = footage->proxy && footage->proxy_path.isEmpty();
  if (!force && (has_proxy || in_progress)) return;

  const int codec = amber::CurrentConfig.proxy_codec == PROXY_CODEC_H264 ? PROXY_CODEC_H264 : PROXY_CODEC_PRORES;
  queue_new_proxy(media, codec, effective_proxy_engine() == PROXY_ENGINE_FFMPEG);
}

void ProxyGenerator::regenerate_media(Media* media, int codec, bool external) {
  queue_new_proxy(media, codec == PROXY_CODEC_H264 ? PROXY_CODEC_H264 : PROXY_CODEC_PRORES, external);
}

void ProxyGenerator::queue_new_proxy(Media* media, int codec, bool external) {
  Footage* footage = media->to_footage();

  ProxyInfo info;
  info.media = media;
  info.keep_alive = media->parentItem() ? media->parentItem()->get_shared_ptr(media) : MediaPtr();
  info.size_multiplier = kProxySizeMultipliers[qBound(0, amber::CurrentConfig.proxy_size_index, 4)];
  info.codec = codec;
  // The external ffmpeg engine is only used for H.264. Its ProRes runs were several times slower than the built-in
  // generator, which is already fast for ProRes.
  info.external = external && info.codec == PROXY_CODEC_H264;
  info.path = proxy_path_for(footage, info.codec);

  footage->proxy = true;
  footage->proxy_path.clear();
  footage->proxy_method.clear();

  queue(info);
}

void ProxyGenerator::queue(const ProxyInfo& info) {
  QMutexLocker lock(&mutex);

  if (!proxy_queue.isEmpty() && proxy_queue.first().media == info.media) {
    // if the thread is currently processing a proxy with the same footage, abort it
    skip = true;
  }

  // scan through the rest of the queue for another proxy with the same footage (start with 1 since we already
  // processed first())
  for (int i = 1; i < proxy_queue.size(); i++) {
    if (proxy_queue.at(i).media == info.media) {
      // found a duplicate, assume the one we're queuing now overrides and delete it
      proxy_queue.removeAt(i);
      i--;
    }
  }

  proxy_queue.append(info);

  waitCond.wakeAll();
}

void ProxyGenerator::cancel() {
  {
    QMutexLocker lock(&mutex);
    cancelled = true;
    skip = true;
    waitCond.wakeAll();
  }

  wait();
}

double ProxyGenerator::get_proxy_progress(Media* m) {
  QMutexLocker lock(&mutex);
  if (!proxy_queue.isEmpty() && proxy_queue.first().media == m) {
    return current_progress;
  }
  return 0.0;
}

// proxy generator is a global omnipotent entity
ProxyGenerator amber::proxy_generator;
