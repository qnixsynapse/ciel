#include "main_window.hpp"
#include "ui/theme_manager.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QIcon>
#include <QLoggingCategory>
#include <QStyleFactory>
#include <QTimer>

int main(int argc, char* argv[]) {
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QLoggingCategory::setFilterRules(QStringLiteral("kf.kio.widgets.kdirmodel.warning=false"));
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("Ciel Studio"));
    app.setOrganizationName(QStringLiteral("Ciel"));
    app.setDesktopFileName(QStringLiteral("ciel-studio"));

    QIcon app_icon;
    for (const int sz : {16, 32, 48, 64, 128, 256}) {
        app_icon.addFile(QStringLiteral(":/icons/ciel-studio-%1.png").arg(sz));
    }
    app.setWindowIcon(app_icon);

    // Preserve native system palette before applying Fusion for consistent flat widgets
    const QPalette native_pal = app.palette();
    if (QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion"))) {
        app.setStyle(fusion);
        app.setPalette(native_pal);
    }

    ciel::studio::ThemeManager theme;
    theme.applyToApplication(&app);

    ciel::studio::MainWindow window(&theme);
    window.show();

    const QString shot_path = QString::fromLocal8Bit(qgetenv("CIEL_SHOT"));
    if (!shot_path.isEmpty()) {
        QTimer::singleShot(1500, [&]() {
            window.grab().save(shot_path);
            app.quit();
        });
    }

    return app.exec();
}
