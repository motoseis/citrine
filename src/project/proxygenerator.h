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

#ifndef PROXYGENERATOR_H
#define PROXYGENERATOR_H

#include <atomic>

#include <QThread>
#include <QVector>
#include <QMutex>
#include <QWaitCondition>

#include "project/media.h"

// Values of Config::proxy_codec
enum ProxyCodec {
  PROXY_CODEC_PRORES = 0,
  PROXY_CODEC_H264 = 1,
};

// Values of Config::proxy_engine
enum ProxyEngine {
  PROXY_ENGINE_BUILTIN = 0,
  PROXY_ENGINE_FFMPEG = 1,
};

// The engine to use: Config::proxy_engine if one was chosen, otherwise external ffmpeg when it is on PATH
int effective_proxy_engine();

// One-line proxy status for display: codec, decoder/encoder, and file size, or a state such as "None" or "Generating..."
QString proxy_status_text(const Footage* footage);

struct ProxyInfo {
  Media* media;
  MediaPtr keep_alive;
  double size_multiplier;
  // ProxyCodec the proxy is written with. Captured when queued, so changing the preference doesn't affect queued work
  int codec;
  // true when the external ffmpeg engine was chosen when queued
  bool external;
  QString path;
};

class ProxyGenerator : public QThread {
  Q_OBJECT
public:
  ProxyGenerator();
  void run() override;
  void queue(const ProxyInfo& info);
  void queue_media(Media* media, bool force);
  // Makes a new proxy with the given ProxyCodec and engine (external = ffmpeg process), ignoring the saved codec and
  // engine preferences. Replaces any proxy already queued for this media.
  void regenerate_media(Media* media, int codec, bool external);
  void cancel();
  double get_proxy_progress(Media *f);
private:
  // queue of footage to process proxies for
  QVector<ProxyInfo> proxy_queue;

  // Shared tail of queue_media() and regenerate_media(): builds the ProxyInfo and queues it
  void queue_new_proxy(Media* media, int codec, bool external);

  // threading objects
  QWaitCondition waitCond;
  QMutex mutex;

  // set to true if you want to permanently close ProxyGenerator
  std::atomic<bool> cancelled{false};

  // set to true if you want to abort the footage currently being processed
  std::atomic<bool> skip{false};

  // stores progress in percent of proxy currently being processed
  std::atomic<double> current_progress{0.0};

  // function that performs the actual transcode
  void transcode(const ProxyInfo& info);
  // runs ffmpeg as a separate process. Returns false if the built-in generator should be used instead
  bool transcode_external(const ProxyInfo& info);
};

namespace amber {
  // proxy generator is a global omnipotent entity
  extern ProxyGenerator proxy_generator;
}

#endif // PROXYGENERATOR_H
