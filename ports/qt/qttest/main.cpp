// qttest (M41): a Qt Widgets window on VEL OS. Its menus (File, Edit) show in the panel; Edit > Copy puts the line's
// text on the clipboard Edit uses, Edit > Paste takes it back. With --selftest it says what it saw: the theme's window
// content colour on the screen, and what was pasted (then it quits)
#include <QApplication>
#include <QClipboard>
#include <QFile>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenuBar>
#include <QVBoxLayout>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

static long on_screen(QRgb colour) // pixels of this colour on the screen (/dev/fb0)
{
    struct { uint32_t width, height, pitch, bpp; } fb;
    int info = open("/dev/fbinfo", O_RDONLY), screen = open("/dev/fb0", O_RDONLY);
    long found = 0;
    if (info >= 0 && screen >= 0 && read(info, &fb, sizeof(fb)) == sizeof(fb) && fb.width <= 4096) {
        QList<uint32_t> row(fb.width);
        for (uint32_t y = 0; y < fb.height; y++) {
            if (lseek(screen, off_t(y) * fb.pitch, SEEK_SET) < 0 || read(screen, row.data(), fb.width * 4) != long(fb.width) * 4) // pread refuses devices
                break;
            for (uint32_t x = 0; x < fb.width; x++)
                found += (row[x] & 0xFFFFFF) == (colour & 0xFFFFFF);
        }
    }
    close(info);
    close(screen);
    return found;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    bool selftest = argc == 2 && strcmp(argv[1], "--selftest") == 0;
    QMainWindow win;
    win.setWindowTitle("Qt test");
    auto *line = new QLineEdit("from qt");
    win.setCentralWidget(line);
    QMenu *file = win.menuBar()->addMenu("&File");
    file->addAction("&Quit", &app, &QApplication::quit);
    QMenu *edit = win.menuBar()->addMenu("&Edit");
    edit->addAction("&Copy", [line] { QApplication::clipboard()->setText(line->text()); });
    edit->addAction("&Paste", [line, selftest, &app, &win] {
        line->setText(QApplication::clipboard()->text());
        if (selftest) { // by now the window has been on the screen a while
            QRgb c = win.palette().color(QPalette::Base).rgb(); // the line edit fills the window
            long n = on_screen(c);
            if (n > 100 * 40)
                printf("qttest: themed\n");
            else // what was drawn instead, to tell a drawing fault from a presenting one
                printf("qttest: not on the screen (%ld of %06x; %dx%d, drew %06x)\n", n, c & 0xFFFFFF, win.width(),
                       win.height(), win.grab().toImage().pixel(2, win.height() - 3) & 0xFFFFFF);
            printf("qttest: pasted %s\n", line->text().toUtf8().constData());
            fflush(stdout);
            app.quit();
        }
    });
    win.resize(300, 120);
    win.show();
    return app.exec();
}
