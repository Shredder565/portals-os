"""QPainter line graphs in the style of Windows 11 Task Manager: a thin border,
a light grid that scrolls with the data, a 1 px line and a translucent fill."""
import math
from collections import deque

from PySide6.QtCore import QPointF, QRectF, QSize, Qt
from PySide6.QtGui import QColor, QPainter, QPainterPath, QPalette, QPen
from PySide6.QtWidgets import QApplication, QSizePolicy, QWidget

HISTORY = 60


def accent():
    return QApplication.palette().color(QPalette.ColorGroup.Active, QPalette.ColorRole.Highlight)


class LineGraph(QWidget):
    """Plots up to two series of the last HISTORY samples.

    maximum=None scales to the largest value seen in the window (network,
    disk speed); otherwise the y axis runs 0..maximum (percentages)."""

    def __init__(self, maximum=100.0, color=None, mini=False, parent=None, second_dashed=True,
                 labels=True):
        super().__init__(parent)
        self.labels = labels and not mini
        self.maximum = maximum
        self.color = color
        self.mini = mini
        self.second_dashed = second_dashed
        self.series = [deque([0.0] * HISTORY, maxlen=HISTORY)]
        self.top_left = self.top_right = self.bottom_left = self.bottom_right = ""
        self.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Expanding)
        self._tick = 0
        if mini:
            self.setFixedSize(68, 44)

    def sizeHint(self):
        return QSize(68, 44) if self.mini else QSize(400, 220)

    def minimumSizeHint(self):
        return QSize(40, 30) if self.mini else QSize(120, 80)

    def set_series_count(self, n):
        while len(self.series) < n:
            self.series.append(deque([0.0] * HISTORY, maxlen=HISTORY))

    def push(self, *values):
        self.set_series_count(len(values))
        for s, v in zip(self.series, values):
            s.append(float(v or 0.0))
        self._tick += 1
        self.update()

    def scale(self):
        if self.maximum:
            return float(self.maximum)
        m = max((max(s) for s in self.series), default=0.0)
        if m <= 0:
            return 1.0
        # round the scale up to 1/2/5 x 10^n for steady axes
        step = 10 ** math.floor(math.log10(m))
        for f in (1, 2, 5, 10):
            if step * f >= m:
                return step * f
        return m

    def base_color(self):
        return QColor(self.color) if self.color else accent()

    def paintEvent(self, _ev):
        p = QPainter(self)
        p.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        pal = self.palette()
        col = self.base_color()
        text_h = (self.fontMetrics().height() + 2) if self.labels else 0
        r = QRectF(0.5, 0.5 + text_h, self.width() - 1.0, self.height() - 1.0 - 2 * text_h)
        if r.height() < 4 or r.width() < 4:
            return
        p.fillRect(r, pal.color(QPalette.ColorRole.Base))
        grid = QColor(col)
        grid.setAlpha(40)
        p.setPen(QPen(grid, 1))
        if not self.mini:
            rows, cols = (10, 20) if self.labels else (5, 6)
            for i in range(1, rows):
                y = r.top() + r.height() * i / rows
                p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y))
            step = r.width() / cols
            shift = (self._tick % 3) * step / 3   # grid scrolls left like Windows
            x = r.left() + step - shift
            while x < r.right():
                p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()))
                x += step
        top = self.scale()
        for idx, s in enumerate(self.series):
            vals = list(s)
            n = len(vals)
            path = QPainterPath()
            for i, v in enumerate(vals):
                x = r.left() + r.width() * i / (n - 1)
                y = r.bottom() - r.height() * min(1.0, max(0.0, v / top))
                if i == 0:
                    path.moveTo(x, y)
                else:
                    path.lineTo(x, y)
            if idx == 0:
                fill = QPainterPath(path)
                fill.lineTo(r.right(), r.bottom())
                fill.lineTo(r.left(), r.bottom())
                fill.closeSubpath()
                fc = QColor(col)
                fc.setAlpha(45)
                p.fillPath(fill, fc)
            pen = QPen(col, 1.2 if self.mini else 1.5)
            if idx > 0 and self.second_dashed:
                pen.setStyle(Qt.PenStyle.DashLine)
            p.setPen(pen)
            p.drawPath(path)
        border = QColor(col)
        border.setAlpha(200)
        p.setPen(QPen(border, 1))
        p.setBrush(Qt.BrushStyle.NoBrush)
        p.drawRect(r)
        if self.labels:
            muted = pal.color(QPalette.ColorRole.PlaceholderText)
            p.setPen(muted)
            fm = self.fontMetrics()
            tr = QRectF(0, 0, self.width(), text_h)
            br = QRectF(0, self.height() - text_h, self.width(), text_h)
            al, ar = Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter, \
                Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter
            p.drawText(tr, al, self.top_left)
            p.drawText(tr, ar, self.top_right)
            p.drawText(br, al, self.bottom_left)
            p.drawText(br, ar, self.bottom_right)
            del fm
        p.end()


class CompositionBar(QWidget):
    """Memory composition: in use | cached | free (like Windows' bar)."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.parts = []   # (fraction, alpha)
        self.setMinimumHeight(30)
        self.setMaximumHeight(40)
        self.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Fixed)

    def set_parts(self, parts):
        self.parts = parts
        self.update()

    def paintEvent(self, _ev):
        p = QPainter(self)
        col = accent()
        r = QRectF(0.5, 0.5, self.width() - 1.0, self.height() - 1.0)
        p.fillRect(r, self.palette().color(QPalette.ColorRole.Base))
        x = r.left()
        for frac, alpha in self.parts:
            w = r.width() * max(0.0, min(1.0, frac))
            c = QColor(col)
            c.setAlpha(alpha)
            p.fillRect(QRectF(x, r.top(), w, r.height()), c)
            if x > r.left():
                p.setPen(QPen(col, 1))
                p.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()))
            x += w
        p.setPen(QPen(col, 1))
        p.drawRect(r)
        p.end()
