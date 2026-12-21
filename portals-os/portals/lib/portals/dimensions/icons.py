"""Toolbar glyphs for Dimensions, drawn with QPainter (thin Fluent-like
strokes) so they look the same with any icon theme."""
from PySide6.QtCore import QPointF, QRectF, Qt
from PySide6.QtGui import QIcon, QPainter, QPainterPath, QPen, QPixmap

SIZE = 20


def _icon(draw, color, size=SIZE, scale=2):
    pm = QPixmap(size * scale, size * scale)
    pm.setDevicePixelRatio(scale)
    pm.fill(Qt.GlobalColor.transparent)
    p = QPainter(pm)
    p.setRenderHint(QPainter.RenderHint.Antialiasing)
    pen = QPen(color, 1.6)
    pen.setCapStyle(Qt.PenCapStyle.RoundCap)
    pen.setJoinStyle(Qt.PenJoinStyle.RoundJoin)
    p.setPen(pen)
    p.setBrush(Qt.BrushStyle.NoBrush)
    draw(p, color)
    p.end()
    return QIcon(pm)


def back(color):
    def d(p, _c):
        p.drawLine(QPointF(4, 10), QPointF(16, 10))
        p.drawPolyline([QPointF(9, 5), QPointF(4, 10), QPointF(9, 15)])
    return _icon(d, color)


def forward(color):
    def d(p, _c):
        p.drawLine(QPointF(4, 10), QPointF(16, 10))
        p.drawPolyline([QPointF(11, 5), QPointF(16, 10), QPointF(11, 15)])
    return _icon(d, color)


def reload(color):
    def d(p, _c):
        p.drawArc(QRectF(4, 4, 12, 12), 60 * 16, 300 * 16)
        p.drawPolyline([QPointF(12.6, 2.6), QPointF(13.2, 5.4), QPointF(10.4, 6.2)])
    return _icon(d, color)


def stop(color):
    def d(p, _c):
        p.drawLine(QPointF(5, 5), QPointF(15, 15))
        p.drawLine(QPointF(15, 5), QPointF(5, 15))
    return _icon(d, color)


def close(color, size=14):
    def d(p, _c):
        p.drawLine(QPointF(4, 4), QPointF(size - 4, size - 4))
        p.drawLine(QPointF(size - 4, 4), QPointF(4, size - 4))
    return _icon(d, color, size)


def plus(color):
    def d(p, _c):
        p.drawLine(QPointF(10, 4), QPointF(10, 16))
        p.drawLine(QPointF(4, 10), QPointF(16, 10))
    return _icon(d, color)


def more(color):
    def d(p, c):
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(c)
        for x in (4.5, 10, 15.5):
            p.drawEllipse(QPointF(x, 10), 1.3, 1.3)
    return _icon(d, color)


def download(color):
    def d(p, _c):
        p.drawLine(QPointF(10, 3), QPointF(10, 13))
        p.drawPolyline([QPointF(5.5, 8.5), QPointF(10, 13), QPointF(14.5, 8.5)])
        p.drawLine(QPointF(4, 17), QPointF(16, 17))
    return _icon(d, color)


def _shield_path():
    path = QPainterPath()
    path.moveTo(10, 2.5)
    path.cubicTo(12.5, 4.2, 14.8, 4.8, 16.5, 4.8)
    path.lineTo(16.5, 9.5)
    path.cubicTo(16.5, 13.6, 13.8, 16.2, 10, 17.8)
    path.cubicTo(6.2, 16.2, 3.5, 13.6, 3.5, 9.5)
    path.lineTo(3.5, 4.8)
    path.cubicTo(5.2, 4.8, 7.5, 4.2, 10, 2.5)
    path.closeSubpath()
    return path


def shield(color, fill=None, off=False):
    def d(p, c):
        if fill is not None:
            p.setBrush(fill)
        p.drawPath(_shield_path())
        if off:
            p.drawLine(QPointF(3, 17), QPointF(17, 3))
        elif fill is not None:
            pen = QPen(c, 1.6)
            pen.setCapStyle(Qt.PenCapStyle.RoundCap)
            p.setPen(pen)
            p.drawPolyline([QPointF(7, 10), QPointF(9.2, 12.2), QPointF(13.2, 7.8)])
    return _icon(d, color)


def lock(color):
    def d(p, _c):
        p.drawRoundedRect(QRectF(5, 9, 10, 8), 1.6, 1.6)
        p.drawArc(QRectF(7, 4, 6, 8), 0, 180 * 16)
        p.drawLine(QPointF(7, 8), QPointF(7, 9))
        p.drawLine(QPointF(13, 8), QPointF(13, 9))
    return _icon(d, color, 20)


def info(color):
    def d(p, c):
        p.drawEllipse(QPointF(10, 10), 6.5, 6.5)
        p.drawLine(QPointF(10, 9), QPointF(10, 13.5))
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(c)
        p.drawEllipse(QPointF(10, 6.6), 0.9, 0.9)
    return _icon(d, color, 20)


def globe(color, size=16):
    def d(p, _c):
        p.setPen(QPen(color, 1.2))
        p.drawEllipse(QPointF(8, 8), 6, 6)
        p.drawEllipse(QRectF(5.2, 2, 5.6, 12))
        p.drawLine(QPointF(2, 8), QPointF(14, 8))
    return _icon(d, color, size)


def app_icon_path():
    """The Dimensions icon: installed in the icon theme, else the source tree."""
    import os
    here = os.path.dirname(os.path.abspath(__file__))
    for p in ("/usr/share/icons/hicolor/scalable/apps/portals-dimensions.svg",
              os.path.normpath(os.path.join(here, "..", "..", "..", "share", "dimensions",
                                            "portals-dimensions.svg"))):
        if os.path.isfile(p):
            return p
    return None


def app_icon():
    icon = QIcon.fromTheme("portals-dimensions")
    if icon.isNull():
        p = app_icon_path()
        if p:
            icon = QIcon(p)
    return icon
