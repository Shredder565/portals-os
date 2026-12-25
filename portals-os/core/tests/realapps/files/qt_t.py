import sys, os
def say(*a): print(*a); sys.stdout.flush()
from PySide6 import QtCore
say('qt core', QtCore.qVersion())
from PySide6 import QtGui
say('qt gui')
from PySide6 import QtWidgets
from PySide6.QtWidgets import *
from PySide6.QtCore import Qt, QTimer, QPoint
from PySide6.QtGui import QAction, QPainter, QColor, QPixmap, QIcon, QPen
def msg(t, c, m): say('qtmsg', m)
QtCore.qInstallMessageHandler(msg)
app = QApplication(sys.argv)
say('app', app.platformName(), app.style().objectName(), QtGui.QFontDatabase.families()[:8], app.font().family())
class Canvas(QWidget):
    def __init__(s): super().__init__(); s.setMinimumSize(220, 120); s.setObjectName('canvas')
    def paintEvent(s, e):
        p = QPainter(s); p.setRenderHint(QPainter.Antialiasing)
        p.fillRect(s.rect(), Qt.white); p.setBrush(QColor(255, 165, 0)); p.setPen(Qt.NoPen); p.drawEllipse(10, 10, 80, 80)
        p.setBrush(QColor(0, 0, 255)); p.drawRect(110, 20, 60, 60); p.setPen(QPen(QColor(0, 128, 0), 3)); p.drawLine(180, 20, 210, 90)
class W(QMainWindow):
    def __init__(s):
        super().__init__(); s.setWindowTitle('Qt on Portals'); c = QWidget(); s.setCentralWidget(c); v = QVBoxLayout(c)
        h = QHBoxLayout(); v.addLayout(h)
        s.edit = QLineEdit(); s.edit.returnPressed.connect(lambda: say('entry=' + s.edit.text())); h.addWidget(s.edit)
        s.b = QPushButton('Press me'); s.b.clicked.connect(lambda: say('button pressed')); h.addWidget(s.b)
        s.b.setToolTip('a tool tip')
        s.cb = QCheckBox('Check'); s.cb.toggled.connect(lambda x: say('check', x)); h.addWidget(s.cb)
        s.combo = QComboBox(); s.combo.addItems(['one', 'two', 'three']); s.combo.currentTextChanged.connect(lambda x: say('combo', x)); h.addWidget(s.combo)
        s.cv = Canvas(); h2 = QHBoxLayout(); v.addLayout(h2); h2.addWidget(s.cv)
        s.list = QListWidget(); s.list.addItems(['item %d' % i for i in range(40)]); h2.addWidget(s.list)
        s.list.currentTextChanged.connect(lambda x: say('list', x))
        s.sl = QSlider(Qt.Horizontal); s.sl.valueChanged.connect(lambda x: say('slider', x)); v.addWidget(s.sl)
        s.txt = QPlainTextEdit('A text\nwith two lines'); v.addWidget(s.txt)
        m = s.menuBar().addMenu('&File')
        a = QAction('&Hello', s); a.setShortcut('Ctrl+H'); a.triggered.connect(lambda: say('menu hello')); m.addAction(a)
        d = QAction('&Dialog...', s); d.triggered.connect(s.dlg); m.addAction(d)
        q = QAction('&Quit', s); q.triggered.connect(s.close); m.addAction(q)
        s.statusBar().showMessage('Ready')
        s.resize(640, 420); s.move(60, 60)
    def dlg(s):
        r = QMessageBox.question(s, 'Question', 'Do you like it?'); say('answer', r.name)
    def closeEvent(s, e): say('closing'); e.accept()
w = W(); w.show()
def ready():
    def at(x): p = x.mapToGlobal(QPoint(0, 0)); return '%d,%d' % (p.x(), p.y())
    say('qt ready', 'canvas=' + at(w.cv), 'button=' + at(w.b), 'check=' + at(w.cb), 'combo=' + at(w.combo), 'list=' + at(w.list), 'slider=' + at(w.sl), 'menu=' + at(w.menuBar()), 'edit=' + at(w.edit), 'geo', w.geometry().getRect(), w.frameGeometry().getRect(), w.screen().geometry().getRect(), w.devicePixelRatio())
    w.edit.setFocus()
QTimer.singleShot(1500, ready)
r = app.exec()
say('bye', r)
