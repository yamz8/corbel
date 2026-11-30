#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPainter>
#include <QPdfWriter>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "fakepicker.h"
#include "planimport.h"
#include "report.h"
#include "store.h"
#include "theme.h"
#include "translator.h"

namespace {

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    QFile file(command);
    const QByteArray script = "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8() +
                              "/response.json'\n";
    if (file.open(QIODevice::WriteOnly))
        file.write(script);
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. A function definition or a non-literal is skipped: those are not
// catalog entries.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                // setBusy, setNotice, phrase, and fail keep the English and translate
                // when the text is shown, so a language switch can rebuild it.
                if ((word != "qsTr" && word != "tr" && word != "setBusy" && word != "setNotice" && word != "phrase" &&
                     word != "failSource") ||
                    i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\''))
                    continue;
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    Q_UNUSED(problems);
    return found;
}

} // namespace

class CorbelTests : public QObject {
    Q_OBJECT

private:
    static QString writeImage(const QString &path, const QSize &size, const QColor &color) {
        QImage image(size, QImage::Format_RGB32);
        image.fill(color);
        image.save(path);
        return path;
    }
    static int pdfPages(const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return -1;
        int count = 0;
        auto pages = QRegularExpression("/Type\\s*/Page[^s]").globalMatch(QString::fromLatin1(file.readAll()));
        while (pages.hasNext()) {
            pages.next();
            ++count;
        }
        return count;
    }
    // A project with one plan, ready for items.
    static QString makeProject(const QTemporaryDir &dir) {
        Store store;
        const QString path = dir.filePath("site.corbel");
        if (!store.create(path, "Site"))
            return {};
        QImage plan(800, 600, QImage::Format_RGB32);
        plan.fill(Qt::white);
        store.addPlan("Ground", plan);
        return path;
    }

private slots:
    void storeCreatesAndReopens()
    {
        QTemporaryDir dir;
        const QString path = makeProject(dir);
        QVERIFY(!path.isEmpty());
        Store store;
        QVERIFY(store.open(path));
        QCOMPARE(store.name(), QString("Site"));
        QCOMPARE(store.plans().size(), 1);
        QCOMPARE(store.planImage(store.plans().first().id).size(), QSize(800, 600));
    }

    void storeRefusesWhatIsNotAProject()
    {
        QTemporaryDir dir;
        QFile file(dir.filePath("notes.corbel"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("hello");
        file.close();
        Store store;
        QVERIFY(!store.open(file.fileName()));
        QVERIFY(!store.isOpen());
        QVERIFY(!store.create(file.fileName(), "x"));
        QCOMPARE(QFileInfo(file.fileName()).size(), 5);
    }

    void storeKeepsItemsAndPhotos()
    {
        QTemporaryDir dir;
        Store store;
        QVERIFY(store.open(makeProject(dir)));
        Item item;
        item.planId = store.plans().first().id;
        item.number = store.nextNumber();
        item.title = "Cracked tile";
        item.due = QDate(2026, 11, 30);
        item.x = .25;
        item.y = .75;
        const int id = store.insertItem(item);
        QVERIFY(id);
        QCOMPARE(store.nextNumber(), 2);
        QVERIFY(store.addPhoto(id, "a.jpg", "jpegdata"));

        const QVariantMap snapshot = store.snapshot(id, true);
        QVERIFY(store.removeItem(id));
        QVERIFY(store.items().isEmpty());
        QVERIFY(store.restore(id, snapshot));
        const Item back = store.item(id);
        QCOMPARE(back.title, QString("Cracked tile"));
        QCOMPARE(back.due, QDate(2026, 11, 30));
        QCOMPARE(back.x, .25);
        QCOMPARE(store.photos(id).size(), 1);
        QCOMPARE(store.photoData(store.photos(id).first().id), QByteArray("jpegdata"));
        QVERIFY(store.restore(id, {}));
        QVERIFY(!store.item(id).id);
    }

    void importsImagesWithoutTouchingThem()
    {
        QTemporaryDir dir;
        const QString path = writeImage(dir.filePath("plan.png"), QSize(6000, 3000), Qt::white);
        const auto modified = QFileInfo(path).lastModified();
        QString error;
        const auto pages = loadPlan(path, &error);
        QCOMPARE(pages.size(), 1);
        QCOMPARE(pages.first().name, QString("plan"));
        // Large plans are scaled to a 4000 pixel long side.
        QCOMPARE(pages.first().size, QSize(4000, 2000));
        QCOMPARE(QFileInfo(path).lastModified(), modified);
        QVERIFY(loadPlan(dir.filePath("missing.pdf"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void importsEveryPageOfAPdf()
    {
        if (QStandardPaths::findExecutable("pdftoppm").isEmpty())
            QSKIP("pdftoppm is not installed");
        QTemporaryDir dir;
        const QString path = dir.filePath("plans.pdf");
        {
            QPdfWriter writer(path);
            QPainter painter(&writer);
            painter.drawText(100, 100, "Ground");
            writer.newPage();
            painter.drawText(100, 100, "First");
        }
        QString error;
        const auto pages = loadPlan(path, &error);
        QCOMPARE(pages.size(), 2);
        QVERIFY(pages[1].name.contains("2"));
        QVERIFY(!QImage::fromData(pages[0].png).isNull());
    }

    void backendAddsEditsAndUndoes()
    {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        QVERIFY(backend.currentPlan() > 0);

        QSignalSpy added(&backend, &Backend::itemAdded);
        const int id = backend.addItem(.5, .4);
        QVERIFY(id);
        QCOMPARE(added.size(), 1);
        QCOMPARE(backend.selectedId(), id);
        backend.setField(id, "title", "  Door sticks ");
        backend.setField(id, "status", 1);
        backend.setField(id, "due", QDate(2026, 12, 1));
        QCOMPARE(backend.selected().value("title").toString(), QString("Door sticks"));
        QCOMPARE(backend.statusCounts().value(1).toInt(), 1);

        backend.undo();
        QVERIFY(!backend.selected().value("due").toDate().isValid());
        backend.undo();
        QCOMPARE(backend.selected().value("status").toInt(), 0);
        backend.redo();
        QCOMPARE(backend.selected().value("status").toInt(), 1);

        backend.removeItem(id);
        QCOMPARE(backend.totalCount(), 0);
        backend.undo();
        QCOMPARE(backend.totalCount(), 1);
        QCOMPARE(backend.selected().value("title").toString(), QString("Door sticks"));
    }

    void unchangedFieldsLeaveNoUndo()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int id = backend.addItem(.1, .1);
        backend.setField(id, "title", "Same");
        QSignalSpy history(&backend, &Backend::historyChanged);
        backend.setField(id, "title", "Same");
        QCOMPARE(history.size(), 0);
    }

    void photosAreAddedAndUndone()
    {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int id = backend.addItem(.3, .3);
        picker.answers = {writeImage(dir.filePath("a.jpg"), QSize(3000, 1500), Qt::red),
                          writeImage(dir.filePath("b.png"), QSize(100, 100), Qt::blue)};
        backend.addPhotos();
        QCOMPARE(picker.lastPurpose, QString("photos"));
        // Picked photos are shrunk in the background, and the window says so.
        QVERIFY(!backend.busy().isEmpty());
        QTRY_COMPARE(backend.selected().value("photos").toList().size(), 2);
        QVERIFY(backend.busy().isEmpty());
        // Photos are kept no larger than 2000 pixels on their long side.
        const int photoId = backend.selected().value("photos").toList().first().toMap().value("id").toInt();
        QCOMPARE(backend.photoImage(photoId, {}).size(), QSize(2000, 1000));
        backend.removePhoto(photoId);
        QCOMPARE(backend.selected().value("photos").toList().size(), 1);
        backend.undo();
        QCOMPARE(backend.selected().value("photos").toList().size(), 2);
        QCOMPARE(backend.store().item(id).id, id);
    }

    void pickedPlansAndReportsAreDoneInTheBackground()
    {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int floors = backend.plans().size();
        picker.answers = {writeImage(dir.filePath("roof.png"), QSize(300, 200), Qt::white)};
        backend.importPlan();
        QVERIFY(!backend.busy().isEmpty());
        // A second import waits for the first rather than running alongside.
        backend.importPlan();
        QTRY_VERIFY(backend.busy().isEmpty());
        QCOMPARE(backend.plans().size(), floors + 1);

        picker.answers = {dir.filePath("closeout")};
        backend.exportReport();
        QVERIFY(!backend.busy().isEmpty());
        QTRY_VERIFY(backend.busy().isEmpty());
        QVERIFY(backend.error().isEmpty());
        QCOMPARE(backend.lastExport(), dir.filePath("closeout.pdf"));
        QVERIFY(QFileInfo(dir.filePath("closeout.pdf")).size() > 0);
    }

    void filtersKeepTheSelectedItem()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int painting = backend.addItem(.2, .2);
        backend.setField(painting, "trade", "Painting");
        const int electrical = backend.addItem(.4, .4);
        backend.setField(electrical, "trade", "Electrical");
        backend.select(0);
        backend.setTradeFilter("Painting");
        QCOMPARE(backend.items()->rowCount(), 1);
        QCOMPARE(backend.pins()->rowCount(), 1);
        // A new item takes the filter's trade, so it stays in the list.
        const int added = backend.addItem(.6, .6);
        QCOMPARE(backend.store().item(added).trade, QString("Painting"));
        QCOMPARE(backend.items()->rowCount(), 2);
        backend.select(electrical);
        QCOMPARE(backend.items()->rowCount(), 3);
        backend.clearFilters();
        QVERIFY(!backend.filtered());
        QCOMPARE(backend.usedTrades(), QStringList({"Electrical", "Painting"}));
    }

    void anOpenProjectSurvivesABadOpen()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        const QString path = makeProject(dir);
        QVERIFY(backend.openProjectAt(path));
        QVERIFY(!backend.openProjectAt(dir.filePath("missing.corbel")));
        QVERIFY(!backend.error().isEmpty());
        QCOMPARE(backend.projectPath(), QFileInfo(path).absoluteFilePath());
    }

    void reportIsWrittenWhole()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        for (int i = 0; i < 60; ++i)
            backend.setField(backend.addItem(i / 60.0, .5), "title", QString("Item %1").arg(i));
        const QString target = dir.filePath("report");
        QVERIFY(backend.exportReportTo(target));
        QFile pdf(target + ".pdf");
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        QVERIFY(pdf.read(5) == "%PDF-");
        // Nothing but the project, its report, and nothing half-written.
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files).size(), 2);

        QString error;
        QVERIFY(!writeReport(backend.store(), dir.filePath("missing/dir/report.pdf"), {}, &error));
        QVERIFY(!error.isEmpty());
    }

    void floorsAreDeletedWithTheirItemsAndComeBack()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int ground = backend.currentPlan();
        QVERIFY(backend.importPlanFrom(writeImage(dir.filePath("first.png"), QSize(400, 300), Qt::white)));
        const int first = backend.currentPlan();
        QVERIFY(first != ground);
        const int id = backend.addItem(.5, .5);
        backend.setField(id, "title", "Loose handrail");
        backend.setFloorFilter(first);

        backend.removePlan(first);
        QCOMPARE(backend.plans().size(), 1);
        QCOMPARE(backend.totalCount(), 0);
        QCOMPARE(backend.currentPlan(), ground);
        QCOMPARE(backend.floorFilter(), 0);
        QCOMPARE(backend.selectedId(), 0);

        backend.undo();
        QCOMPARE(backend.plans().size(), 2);
        QCOMPARE(backend.currentPlan(), first);
        QCOMPARE(backend.store().item(id).title, QString("Loose handrail"));
        QCOMPARE(backend.planImage(first).size(), QSize(400, 300));
        backend.redo();
        QCOMPARE(backend.plans().size(), 1);
    }

    void importsAndRenamesAreUndone()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int ground = backend.currentPlan();
        backend.renamePlan(ground, "Level 0");
        QCOMPARE(backend.store().plan(ground).name, QString("Level 0"));
        QVERIFY(backend.importPlanFrom(writeImage(dir.filePath("roof.png"), QSize(200, 100), Qt::gray)));
        QCOMPARE(backend.plans().size(), 2);
        backend.undo();
        QCOMPARE(backend.plans().size(), 1);
        QCOMPARE(backend.currentPlan(), ground);
        backend.undo();
        QCOMPARE(backend.store().plan(ground).name, QString("Ground"));
        backend.redo();
        backend.redo();
        QCOMPARE(backend.plans().size(), 2);
    }

    void filteredReportsHoldOnlyWhatMatches()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int ground = backend.currentPlan();
        QVERIFY(backend.importPlanFrom(writeImage(dir.filePath("first.png"), QSize(400, 300), Qt::white)));
        backend.setField(backend.addItem(.5, .5), "trade", "Electrical");
        backend.setCurrentPlan(ground);
        backend.setField(backend.addItem(.2, .2), "trade", "Painting");
        backend.select(0);

        backend.setTradeFilter("Electrical");
        QCOMPARE(backend.reportCount(), 1);
        QVERIFY(backend.exportReportTo(dir.filePath("electrical.pdf")));
        backend.clearFilters();
        QVERIFY(backend.exportReportTo(dir.filePath("all.pdf")));
        // The table, then the Electrical item's one floor; the full report
        // has both floors.
        QCOMPARE(pdfPages(dir.filePath("electrical.pdf")), 2);
        QCOMPARE(pdfPages(dir.filePath("all.pdf")), 3);
        QCOMPARE(filterDescription(backend.store(), ItemFilter{"Electrical", "", 0, 2}), QString("Done · Electrical"));
    }

    void statusesHaveNamesAndPrintColors()
    {
        QCOMPARE(statusLabel(0), QString("Open"));
        QCOMPARE(statusLabel(2), QString("Done"));
        QVERIFY(statusPrintColor(0) != statusPrintColor(2));
    }

    void themeReadsThePalette()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QFile colors(dir.path() + "/theme/colors.toml");
        QVERIFY(colors.open(QIODevice::WriteOnly));
        colors.write("mode = \"light\"\n"
                     "accent = \"#112233\"\n"
                     "bg = #fafafa # paper\n"
                     "foreground = '#202020'\n"
                     "color1 = \"#aa0000\"\n"
                     "green = \"#00aa00\"\n");
        colors.close();
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.open(), QColor("#aa0000"));
        QCOMPARE(theme.done(), QColor("#00aa00"));
        QCOMPARE(theme.progress(), QColor("#F5A524"));
        QVERIFY(theme.light());
    }

    void themeFallsBack()
    {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QCOMPARE(theme.background(), QColor("#0e0e10"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads()
    {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QFile response(hypr.filePath("response.json"));
        QVERIFY(response.open(QIODevice::WriteOnly));
        response.write("{\"int\":4}");
        response.close();
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *socket = events.nextPendingConnection();
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(response.open(QIODevice::WriteOnly | QIODevice::Truncate));
        response.write("{\"int\":10}");
        response.close();
        QTest::qWait(200);
        QCOMPARE(theme.radius(), 4);
        socket->write("configreloaded>>\n");
        socket->flush();
        QTRY_COMPARE(theme.radius(), 10);
        QVERIFY(lines(hypr.filePath("calls")) >= 2);
    }

    void undoRenameKeepsTheFloorsItems()
    {
        QTemporaryDir dir;
        Backend backend(nullptr);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        const int plan = backend.currentPlan();
        const int id = backend.addItem(.2, .3);
        backend.setField(id, "title", "Cracked tile");
        QVERIFY(backend.addPhotosFrom({writeImage(dir.filePath("crack.jpg"), QSize(40, 30), Qt::red)}));
        backend.renamePlan(plan, "Level 0");
        QCOMPARE(backend.store().plan(plan).name, QString("Level 0"));
        backend.undo();
        QCOMPARE(backend.store().plan(plan).name, QString("Ground"));
        QCOMPARE(backend.totalCount(), 1);
        QCOMPARE(backend.store().item(id).title, QString("Cracked tile"));
        QCOMPARE(backend.store().photos(id).size(), 1);
    }

    void workIsRefusedWhileBusy()
    {
        QTemporaryDir dir;
        FakePicker picker;
        Backend backend(&picker);
        QVERIFY(backend.openProjectAt(makeProject(dir)));
        picker.answers = {writeImage(dir.filePath("roof.png"), QSize(80, 60), Qt::white)};
        backend.importPlan();
        QVERIFY(!backend.busy().isEmpty());
        backend.exportReport();
        QCOMPARE(picker.lastPurpose, QString("plan"));
        QVERIFY(backend.error().contains("Wait"));
        backend.newProject();
        QCOMPARE(picker.lastPurpose, QString("plan"));
    }

    void catalogsListTheSourceStrings()
    {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"} ||
                                    value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne()
    {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &placeholder) { return placeholder.endsWith('n') && !has.contains(placeholder); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void translatorFallsBackToEnglish()
    {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "pt-BR\n");
        write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})");
        write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorPicksPluralForms()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"}})");
        write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(Translator::pluralCategory("ar", 11), QString("many"));
        QCOMPARE(Translator::pluralCategory("ja", 1), QString("other"));
    }

private:
    static void write(const QString &path, const QByteArray &contents)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(contents);
    }
};

int runCorbelTests(int argc, char **argv)
{
    CorbelTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "corbel_tests.moc"
