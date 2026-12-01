#include "editor_terminal.hpp"
#include <QClipboard>
#include <QCoreApplication>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QQuickPaintedItem>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace wam::qt {
namespace {
QColor resolve(int value, QColor fallback, bool light) {
  if (value < 0)
    return fallback;
  if (value >= 0x1000000)
    return QColor::fromRgb(value & 0xffffff);
  static const QRgb darkAnsi[] = {0x202020, 0xf08080, 0x86ce91, 0xe6c97f, 0x82aef2, 0xc298e5, 0x73c8cb, 0xd4d4d4,
                                  0x858585, 0xffa3a0, 0xa1e8a9, 0xfce397, 0xa1caff, 0xddb4fc, 0x96e1e4, 0xffffff};
  static const QRgb lightAnsi[] = {0x202020, 0xa33032, 0x286533, 0x805e16, 0x28578c, 0x754691, 0x18636b, 0xbcbcbc,
                                   0x656565, 0xb83b3e, 0x377646, 0x87681e, 0x3468a3, 0x86549f, 0x29717a, 0xffffff};
  if (value < 16)
    return QColor::fromRgb((light ? lightAnsi : darkAnsi)[value]);
  if (value >= 232) {
    const int g = 8 + (value - 232) * 10;
    return QColor(g, g, g);
  }
  constexpr int levels[] = {0, 95, 135, 175, 215, 255};
  const int i = value - 16;
  return QColor(levels[i / 36], levels[i / 6 % 6], levels[i % 6]);
}
#ifdef Q_OS_MACOS
constexpr auto physicalControl = Qt::MetaModifier;
#else
constexpr auto physicalControl = Qt::ControlModifier;
#endif
} // namespace

// One scene-graph texture per visible row. Input notifications compare the
// new cells; untouched rows retain both their pixels and their texture.
class TerminalRow final : public QQuickPaintedItem {
public:
  TerminalRow(EditorTerminal *parent, QFont font, int width)
      : QQuickPaintedItem(parent), terminal(parent), face(std::move(font)), advance(width) {}
  EditorTerminal *terminal;
  QFont face;
  int advance;
  std::vector<WamCell> cells;
  std::pair<int, int> selected{-1, -1};
  void paint(QPainter *p) override {
    const auto palette = terminal->terminalPalette();
    const auto base = palette.base().color();
    const bool light = base.lightness() > 128;
    const int baseline = QFontMetrics(face).ascent();
    for (int i = 0; i < int(cells.size()); ++i) {
      const auto &c = cells[i];
      if (!c.width)
        continue;
      QColor fg = resolve(c.fg, palette.text().color(), light);
      QColor bg = resolve(c.bg, base, light);
      if (c.flags & 8)
        std::swap(fg, bg);
      if (i >= selected.first && i < selected.second) {
        fg = palette.highlightedText().color();
        bg = palette.highlight().color();
      }
      const QRect rect(i * advance, 0, c.width * advance, int(height()));
      if (bg != base)
        p->fillRect(rect, bg);
      if (c.length) {
        auto font = face;
        font.setBold(c.flags & 1);
        font.setItalic(c.flags & 2);
        font.setUnderline(c.flags & 4);
        p->setFont(font);
        if (c.flags & 32)
          fg.setAlphaF(0.7);
        p->setPen(fg);
        p->drawText(rect.x(), baseline, QString::fromUtf8(reinterpret_cast<const char *>(c.text), c.length));
      }
      if (c.flags & 16)
        p->fillRect(QRect(rect.x(), 1, 2, rect.height() - 2), palette.highlight());
    }
  }
};

EditorTerminal::EditorTerminal(QQuickItem *parent)
    : QQuickItem(parent), font_(QFontDatabase::systemFont(QFontDatabase::FixedFont)) {
  font_.setPixelSize(13);
  QFontMetricsF metrics(font_);
  cellWidth_ = int(std::ceil(metrics.horizontalAdvance('M')));
  lineHeight_ = int(std::ceil(metrics.height())) + 2;
  setAcceptedMouseButtons(Qt::LeftButton);
  setActiveFocusOnTab(true);
  setClip(true);
}
EditorTerminal::~EditorTerminal() {
  delete input_;
  delete output_;
  if (term_)
    wam_term_close(term_);
}
void EditorTerminal::setColors(const QVariantMap &colors) {
  if (colors_ == colors)
    return;
  colors_ = colors;
  palette_.setColor(QPalette::Base, colors.value("base").value<QColor>());
  palette_.setColor(QPalette::Text, colors.value("text").value<QColor>());
  palette_.setColor(QPalette::Highlight, colors.value("highlight").value<QColor>());
  palette_.setColor(QPalette::HighlightedText, colors.value("highlightedText").value<QColor>());
  if (term_)
    wam_term_colors(term_, palette_.text().color().rgb(), palette_.base().color().rgb());
  for (auto *line : lines_)
    line->update();
  emit colorsChanged();
}
void EditorTerminal::start(const QVariantMap &env) {
  if (term_)
    return;
  delete input_;
  input_ = nullptr;
  delete output_;
  output_ = nullptr;
  rows_ = std::clamp(int(height()) / lineHeight_, 1, 256);
  cols_ = std::clamp(int(width()) / cellWidth_, 1, 512);
  const auto socket = QFile::encodeName(env.value("socket").toString());
  if (!socket.isEmpty())
    term_ = wam_term_open(QFile::encodeName(env.value("cwd").toString()), socket,
                          QFile::encodeName(QCoreApplication::applicationDirPath()), rows_, cols_);
  if (!term_) {
    status_ = tr("Could not start the terminal");
    emit statusChanged();
    return;
  }
  wam_term_colors(term_, palette_.text().color().rgb(), palette_.base().color().rgb());
  status_.clear();
  emit statusChanged();
  input_ = new QSocketNotifier(wam_term_fd(term_), QSocketNotifier::Read, this);
  output_ = new QSocketNotifier(wam_term_fd(term_), QSocketNotifier::Write, this);
  output_->setEnabled(false);
  connect(input_, &QSocketNotifier::activated, this, [this] {
    if (!wam_term_read(term_)) {
      input_->setEnabled(false);
      output_->setEnabled(false);
      refresh();
      wam_term_close(term_);
      term_ = nullptr;
      status_ = tr("Shell exited");
      emit statusChanged();
      return;
    }
    output_->setEnabled(input_->isEnabled() && wam_term_pending(term_));
    refresh();
  });
  connect(output_, &QSocketNotifier::activated, this, [this] { send({}); });
  layout();
}
void EditorTerminal::geometryChange(const QRectF &geometry, const QRectF &before) {
  QQuickItem::geometryChange(geometry, before);
  if (term_ && geometry.size() != before.size() && width() > 0 && height() > 0)
    layout();
}
void EditorTerminal::layout() {
  const int rows = std::clamp(int(height()) / lineHeight_, 1, 256);
  const int cols = std::clamp(int(width()) / cellWidth_, 1, 512);
  if (rows != rows_ || cols != cols_) {
    if (!wam_term_resize(term_, rows, cols))
      return;
    rows_ = rows;
    cols_ = cols;
    anchor_ = extent_ = -1;
  }
  while (int(lines_.size()) > rows_) {
    delete lines_.back();
    lines_.pop_back();
  }
  while (int(lines_.size()) < rows_) {
    auto *line = new TerminalRow(this, font_, cellWidth_);
    line->setY(lines_.size() * lineHeight_);
    line->setHeight(lineHeight_);
    lines_.push_back(line);
  }
  for (auto *line : lines_)
    line->setWidth(cols_ * cellWidth_);
  refresh();
}
void EditorTerminal::refresh() {
  std::vector<WamCell> cells(cols_);
  const auto [first, last] = std::minmax(anchor_, extent_);
  for (int r = 0; r < int(lines_.size()); ++r) {
    auto *line = lines_[r];
    wam_term_row(term_, r, cells.data(), cols_);
    const std::pair span{std::clamp(first - r * cols_, 0, cols_), std::clamp(last - r * cols_, 0, cols_)};
    if (line->selected == span && line->cells.size() == cells.size() &&
        !std::memcmp(line->cells.data(), cells.data(), cells.size() * sizeof(WamCell)))
      continue;
    line->cells = cells;
    line->selected = span;
    line->update();
  }
}
void EditorTerminal::send(const QByteArray &bytes) {
  if (!term_ || !input_->isEnabled())
    return;
  const bool ok = wam_term_write(term_, reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
  output_->setEnabled(ok && wam_term_pending(term_));
  if (!ok) {
    status_ = tr("Terminal input unavailable");
    emit statusChanged();
  }
}
int EditorTerminal::cellAt(const QPointF &point) const {
  return std::clamp(int(point.y()) / lineHeight_, 0, rows_ - 1) * cols_ +
         std::clamp(int(point.x() / cellWidth_ + 0.5), 0, cols_);
}
void EditorTerminal::mousePressEvent(QMouseEvent *e) {
  forceActiveFocus(Qt::MouseFocusReason);
  if (term_) {
    anchor_ = extent_ = cellAt(e->position());
    refresh();
  }
}
void EditorTerminal::mouseMoveEvent(QMouseEvent *e) {
  if (term_) {
    extent_ = cellAt(e->position());
    refresh();
  }
}
void EditorTerminal::copy() const {
  const bool all = anchor_ == extent_;
  const auto [first, last] = std::minmax(anchor_, extent_);
  QStringList text;
  for (int r = 0; r < int(lines_.size()); ++r) {
    const int lo = all ? 0 : std::max(0, first - r * cols_);
    const int hi = all ? cols_ : std::min(cols_, last - r * cols_);
    if (hi <= lo)
      continue;
    QString row;
    for (int i = lo; i < hi; ++i) {
      const auto &c = lines_[r]->cells[i];
      if (c.width)
        row += c.length ? QString::fromUtf8(reinterpret_cast<const char *>(c.text), c.length) : QStringLiteral(" ");
    }
    while (row.endsWith(' '))
      row.chop(1);
    text << row;
  }
  QGuiApplication::clipboard()->setText(text.join('\n'));
}
bool EditorTerminal::event(QEvent *e) {
  // Tab, Shift-Tab and Escape belong to foreground terminal applications.
  if (e->type() == QEvent::KeyPress && hasActiveFocus()) {
    keyPressEvent(static_cast<QKeyEvent *>(e));
    e->accept();
    return true;
  }
  if (e->type() == QEvent::ShortcutOverride) {
    const auto *key = static_cast<QKeyEvent *>(e);
    if (key->key() != Qt::Key_QuoteLeft || key->modifiers() != physicalControl) {
      e->accept();
      return true;
    }
  }
  return QQuickItem::event(e);
}
void EditorTerminal::keyPressEvent(QKeyEvent *e) {
  if (!term_)
    return;
  const int key = e->key();
  const auto mods = e->modifiers();
#ifdef Q_OS_MACOS
  const auto clipboardMods = Qt::KeyboardModifiers(Qt::ControlModifier);
#else
  const auto clipboardMods = Qt::ControlModifier | Qt::ShiftModifier;
#endif
  if (mods == clipboardMods && key == Qt::Key_C) {
    copy();
    return;
  }
  const auto modes = wam_term_modes(term_);
  QByteArray bytes;
  if (mods == clipboardMods && key == Qt::Key_V) {
    bytes = QGuiApplication::clipboard()->text().toUtf8();
    bytes.replace("\r\n", "\n").replace('\n', '\r');
    if (modes & 2)
      bytes = "\x1b[200~" + bytes.replace("\x1b", "") + "\x1b[201~";
  } else if (mods.testFlag(physicalControl) && key >= Qt::Key_At && key <= Qt::Key_Underscore) {
    bytes += char(key & 31);
  } else if (mods.testFlag(physicalControl) && key == Qt::Key_Space) {
    bytes.append(char(0));
  } else if (key >= Qt::Key_F1 && key <= Qt::Key_F12) {
    static const char *const functions[] = {"\x1bOP",   "\x1bOQ",   "\x1bOR",   "\x1bOS",   "\x1b[15~", "\x1b[17~",
                                            "\x1b[18~", "\x1b[19~", "\x1b[20~", "\x1b[21~", "\x1b[23~", "\x1b[24~"};
    bytes = functions[key - Qt::Key_F1];
  } else {
    const QByteArray cursor = modes & 1 ? "\x1bO" : "\x1b[";
    switch (key) {
    case Qt::Key_Up:
      bytes = cursor + "A";
      break;
    case Qt::Key_Down:
      bytes = cursor + "B";
      break;
    case Qt::Key_Right:
      bytes = cursor + "C";
      break;
    case Qt::Key_Left:
      bytes = cursor + "D";
      break;
    case Qt::Key_Home:
      bytes = cursor + "H";
      break;
    case Qt::Key_End:
      bytes = cursor + "F";
      break;
    case Qt::Key_Insert:
      bytes = "\x1b[2~";
      break;
    case Qt::Key_Delete:
      bytes = "\x1b[3~";
      break;
    case Qt::Key_PageUp:
      bytes = "\x1b[5~";
      break;
    case Qt::Key_PageDown:
      bytes = "\x1b[6~";
      break;
    case Qt::Key_Backspace:
      bytes = "\x7f";
      break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
      bytes = "\r";
      break;
    case Qt::Key_Tab:
      bytes = "\t";
      break;
    case Qt::Key_Backtab:
      bytes = "\x1b[Z";
      break;
    case Qt::Key_Escape:
      bytes = "\x1b";
      break;
    default:
      bytes = e->text().toUtf8();
      break;
    }
    if (mods.testFlag(Qt::AltModifier) && !bytes.isEmpty())
      bytes.prepend('\x1b');
  }
  if (!bytes.isEmpty()) {
    anchor_ = extent_ = -1;
    send(bytes);
    refresh();
  }
}
void EditorTerminal::wheelEvent(QWheelEvent *e) {
  if (!term_)
    return;
  const int dy = e->angleDelta().y() ? e->angleDelta().y() : e->pixelDelta().y();
  if (!dy)
    return;
  const auto modes = wam_term_modes(term_);
  if (modes & 8) {
    const int x = std::clamp(int(e->position().x()) / cellWidth_ + 1, 1, cols_);
    const int y = std::clamp(int(e->position().y()) / lineHeight_ + 1, 1, rows_);
    send(QString("\x1b[<%1;%2;%3M").arg(dy > 0 ? 64 : 65).arg(x).arg(y).toLatin1());
  } else if (modes & 4) {
    send(QByteArray(modes & 1 ? "\x1bO" : "\x1b[") + (dy > 0 ? "A" : "B"));
  } else {
    wam_term_scroll(term_, (dy > 0 ? 1 : -1) * 3);
    anchor_ = extent_ = -1;
    refresh();
  }
  e->accept();
}
} // namespace wam::qt
