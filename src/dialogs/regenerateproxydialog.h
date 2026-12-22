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

#ifndef REGENERATEPROXYDIALOG_H
#define REGENERATEPROXYDIALOG_H

#include <QDialog>

class QComboBox;

// Asks which codec and engine to use when regenerating proxies. The choice applies only to this regeneration; it does
// not change the saved proxy preferences.
class RegenerateProxyDialog : public QDialog {
  Q_OBJECT
 public:
  // Starts with the codec and engine from the preferences
  explicit RegenerateProxyDialog(QWidget* parent);

  // A ProxyCodec value
  int codec() const;
  // true for the external ffmpeg engine. Always false for ProRes, which only the built-in generator makes.
  bool external() const;

 private:
  QComboBox* codec_combo_;
  QComboBox* engine_combo_;
};

#endif  // REGENERATEPROXYDIALOG_H
