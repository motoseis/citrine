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

#include "regenerateproxydialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QVBoxLayout>

#include "global/config.h"
#include "project/proxygenerator.h"

RegenerateProxyDialog::RegenerateProxyDialog(QWidget* parent) : QDialog(parent) {
  setWindowTitle(tr("Regenerate Proxy"));

  QVBoxLayout* layout = new QVBoxLayout(this);
  layout->addWidget(new QLabel(tr("Choose how the proxy is made. This applies only to this regeneration."), this));

  QFormLayout* form = new QFormLayout();

  codec_combo_ = new QComboBox(this);
  codec_combo_->addItem(tr("ProRes Proxy (larger, intra-frame; good for color grading)"));
  codec_combo_->addItem(tr("H.264 GOP 2 (smaller; fine for most effects)"));
  codec_combo_->setCurrentIndex(amber::CurrentConfig.proxy_codec == PROXY_CODEC_H264 ? PROXY_CODEC_H264
                                                                                     : PROXY_CODEC_PRORES);
  form->addRow(tr("Codec:"), codec_combo_);

  engine_combo_ = new QComboBox(this);
  engine_combo_->addItem(tr("Built-in"));
  engine_combo_->addItem(tr("External ffmpeg, H.264 only (from PATH)"));
  engine_combo_->setCurrentIndex(effective_proxy_engine());
  form->addRow(tr("Engine:"), engine_combo_);

  layout->addLayout(form);

  // The external engine only makes H.264, so its choice is greyed out while ProRes is selected
  auto update_engine_enabled = [this](int index) { engine_combo_->setEnabled(index == PROXY_CODEC_H264); };
  update_engine_enabled(codec_combo_->currentIndex());
  connect(codec_combo_, &QComboBox::currentIndexChanged, this, update_engine_enabled);

  QDialogButtonBox* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
  connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  layout->addWidget(buttons);
}

int RegenerateProxyDialog::codec() const {
  return codec_combo_->currentIndex() == PROXY_CODEC_H264 ? PROXY_CODEC_H264 : PROXY_CODEC_PRORES;
}

bool RegenerateProxyDialog::external() const {
  return codec() == PROXY_CODEC_H264 && engine_combo_->currentIndex() == PROXY_ENGINE_FFMPEG;
}
