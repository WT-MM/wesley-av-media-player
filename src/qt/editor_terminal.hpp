#pragma once
#include "wam_terminal.h"
#include <QFont>
#include <QPalette>
#include <QQuickItem>
#include <QSocketNotifier>
#include <vector>

namespace wam::qt {
class TerminalRow;
class EditorTerminal : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(QVariantMap colors READ colors WRITE setColors NOTIFY colorsChanged)
  Q_PROPERTY(bool stopped READ stopped NOTIFY statusChanged)
  Q_PROPERTY(QString status READ status NOTIFY statusChanged)
public:
  explicit EditorTerminal(QQuickItem *parent = nullptr);
  ~EditorTerminal() override;
  Q_INVOKABLE void start(const QVariantMap &environment);
  QVariantMap colors() const { return colors_; }
  QPalette terminalPalette() const { return palette_; }
  void setColors(const QVariantMap &colors);
  bool stopped() const { return !term_; }
  QString status() const { return status_; }
signals:
  void colorsChanged();
  void statusChanged();

protected:
  bool event(QEvent *event) override;
  void geometryChange(const QRectF &geometry, const QRectF &before) override;
  void keyPressEvent(QKeyEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void mouseMoveEvent(QMouseEvent *event) override;
  void wheelEvent(QWheelEvent *event) override;

private:
  void layout();
  void refresh();
  void send(const QByteArray &bytes);
  void copy() const;
  int cellAt(const QPointF &point) const;
  WamTerminal *term_ = nullptr;
  QSocketNotifier *input_ = nullptr, *output_ = nullptr;
  QVariantMap colors_;
  QPalette palette_;
  QFont font_;
  QString status_;
  int cellWidth_, lineHeight_, rows_ = 0, cols_ = 0;
  int anchor_ = -1, extent_ = -1;
  std::vector<TerminalRow *> lines_;
};
} // namespace wam::qt
