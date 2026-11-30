#include "backend.h"

#include "filepicker.h"
#include "planimport.h"
#include "report.h"

#include <QBuffer>
#include <QCollator>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoopLocker>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImageReader>
#include <QMutexLocker>
#include <QSettings>
#include <QStandardPaths>
#include <QtConcurrent>

#include <memory>

namespace {
constexpr int UndoLimit = 50;

Message phrase(const char *source, const QStringList &args = {}, int n = -1) {
    Message message;
    message.context = "Backend";
    message.source = source;
    message.args = args;
    message.n = n;
    return message;
}

// Trades every punch list starts with; anything typed in is added beside them.
QStringList defaultTrades() {
    return {QObject::tr("General"),   QObject::tr("Electrical"), QObject::tr("Plumbing"), QObject::tr("HVAC"),
            QObject::tr("Drywall"),   QObject::tr("Painting"),   QObject::tr("Flooring"), QObject::tr("Carpentry"),
            QObject::tr("Doors"),     QObject::tr("Windows"),    QObject::tr("Roofing"),  QObject::tr("Concrete"),
            QObject::tr("Tiling"),    QObject::tr("Fire safety"), QObject::tr("Landscaping"), QObject::tr("Cleaning")};
}

QStringList sorted(QStringList list) {
    list.removeAll(QString());
    list.removeDuplicates();
    QCollator collator;
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(list.begin(), list.end(), collator);
    return list;
}

FileFilter projectFilter() { return {QObject::tr("Corbel projects"), {"*.corbel"}, {}}; }
}

Backend::Backend(FilePicker *picker, QObject *parent) : QObject(parent), m_picker(picker) {
    if (m_picker) {
        connect(m_picker, &FilePicker::selected, this, &Backend::pickerSelected);
        connect(m_picker, &FilePicker::failed, this, [this](const QString &message) { setError(message); });
    }
}

Backend::~Backend() = default;

QVariantList Backend::plans() const {
    if (!isOpen())
        return {};
    QVariantList list;
    for (const auto &plan : m_store.plans()) {
        int count = 0;
        for (const auto &item : m_all)
            count += item.planId == plan.id;
        list << QVariantMap{{"id", plan.id}, {"name", plan.name}, {"width", plan.width},
                            {"height", plan.height}, {"count", count}};
    }
    return list;
}

void Backend::setCurrentPlan(int id) {
    if (id == m_currentPlan)
        return;
    m_currentPlan = id;
    emit currentPlanChanged();
    regroup();
}

QSize Backend::currentPlanSize() const {
    if (!isOpen())
        return {};
    const Plan plan = m_store.plan(m_currentPlan);
    return QSize(plan.width, plan.height);
}

QVariantMap Backend::selected() const {
    if (!isOpen())
        return {};
    for (const auto &item : m_all)
        if (item.id == m_selectedId) {
            QVariantMap map = Store::itemToMap(item);
            map.insert("planName", m_planNames.value(item.planId));
            QVariantList photos;
            for (const auto &photo : m_store.photos(item.id))
                photos << QVariantMap{{"id", photo.id}, {"name", photo.name}};
            map.insert("photos", photos);
            return map;
        }
    return {};
}

QStringList Backend::trades() const { return sorted(defaultTrades() + usedTrades()); }

QStringList Backend::usedTrades() const {
    QStringList list;
    for (const auto &item : m_all)
        list << item.trade;
    return sorted(list);
}

QStringList Backend::assignees() const {
    QStringList list;
    for (const auto &item : m_all)
        list << item.assignee;
    return sorted(list);
}

QVariantList Backend::statusCounts() const {
    int counts[3] = {0, 0, 0};
    for (const auto &item : m_all)
        counts[qBound(0, item.status, 2)]++;
    return {counts[0], counts[1], counts[2]};
}

int Backend::reportCount() const {
    int count = 0;
    for (const auto &item : m_all)
        count += m_filter.matches(item);
    return count;
}

void Backend::setFilter(const ItemFilter &filter) {
    if (filter == m_filter)
        return;
    m_filter = filter;
    emit filtersChanged();
    regroup();
    // The report's item count follows the filter.
    emit itemsChanged();
}

void Backend::setTradeFilter(const QString &trade) {
    ItemFilter filter = m_filter;
    filter.trade = trade;
    setFilter(filter);
}

void Backend::setAssigneeFilter(const QString &assignee) {
    ItemFilter filter = m_filter;
    filter.assignee = assignee;
    setFilter(filter);
}

void Backend::setFloorFilter(int planId) {
    ItemFilter filter = m_filter;
    filter.floor = planId;
    if (planId)
        setCurrentPlan(planId);
    setFilter(filter);
}

void Backend::setStatusFilter(int status) {
    ItemFilter filter = m_filter;
    filter.status = status;
    setFilter(filter);
}

void Backend::clearFilters() { setFilter({}); }

// The selected item always shows, so a new item doesn't vanish into a filter
// before it has been given the trade or status the filter is looking for.
bool Backend::matches(const Item &item, bool ignoreFloor) const {
    if (item.id == m_selectedId)
        return true;
    ItemFilter filter = m_filter;
    if (ignoreFloor)
        filter.floor = 0;
    return filter.matches(item);
}

// Reads the project again after a change to it.
void Backend::refresh() {
    m_all = m_store.isOpen() ? m_store.items() : QList<Item>();
    m_photoCounts = m_store.isOpen() ? m_store.photoCounts() : QHash<int, int>();
    m_planNames.clear();
    if (m_store.isOpen())
        for (const auto &plan : m_store.plans())
            m_planNames.insert(plan.id, plan.name);
    emit itemsChanged();
    emit plansChanged();
    regroup();
}

// Sorts what is already read into the list and the pins, for a change of
// selection, floor, or filter, which the project itself doesn't see.
void Backend::regroup() {
    QList<Item> listed, pinned;
    for (const auto &item : m_all) {
        if (matches(item, false))
            listed << item;
        if (item.planId == m_currentPlan && matches(item, true))
            pinned << item;
    }
    m_items.setItems(listed, m_planNames, m_photoCounts);
    m_pins.setItems(pinned, m_planNames, m_photoCounts);
    emit selectionChanged();
}

int Backend::generation() const {
    QMutexLocker lock(&m_cacheLock);
    return m_generation;
}

QImage Backend::planImage(int id) {
    int generation = 0;
    {
        QMutexLocker lock(&m_cacheLock);
        if (const QImage *cached = m_planCache.object(id))
            return *cached;
        generation = m_generation;
    }
    const QImage image = m_store.planImage(id);
    QMutexLocker lock(&m_cacheLock);
    // A request that started before the project changed must not cache the old
    // picture under an id the new project has reused.
    if (generation == m_generation && !m_planCache.object(id))
        m_planCache.insert(id, new QImage(image), qMax<qsizetype>(1, image.sizeInBytes() >> 20));
    return image;
}

// A thumbnail is decoded straight at its size, which JPEG makes much quicker
// than decoding the whole photo and shrinking it.
QImage Backend::photoImage(int id, const QSize &requested) {
    QByteArray data = m_store.photoData(id);
    QBuffer buffer(&data);
    QImageReader reader(&buffer);
    if (requested.isValid() && !requested.isEmpty() && reader.size().isValid())
        reader.setScaledSize(reader.size().scaled(requested, Qt::KeepAspectRatio));
    return reader.read();
}

QString Backend::folder() const {
    const QString remembered = QSettings().value("folder").toString();
    if (QDir(remembered).exists())
        return remembered;
    const QString documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return QDir(documents).exists() ? documents : QDir::homePath();
}

void Backend::rememberFolder(const QString &path) { QSettings().setValue("folder", QFileInfo(path).absolutePath()); }

bool Backend::refuseWhileBusy() {
    if (m_busy.isEmpty())
        return false;
    setError(phrase("Wait until the current work finishes."));
    return true;
}

void Backend::newProject() {
    if (!m_picker || refuseWhileBusy())
        return;
    m_picker->save("new", tr("New Project"), folder() + "/" + tr("Punch list") + ".corbel", projectFilter());
}

void Backend::openProject() {
    if (!m_picker || refuseWhileBusy())
        return;
    m_picker->open("open", tr("Open Project"), {projectFilter()}, false, folder());
}

void Backend::importPlan() {
    if (!isOpen() || !m_picker || refuseWhileBusy())
        return;
    m_picker->open("plan", tr("Import Floor Plan"),
                   {{tr("Plans"), {"*.pdf", "*.png", "*.jpg", "*.jpeg", "*.webp"}, {"application/pdf", "image/*"}}},
                   false, folder());
}

void Backend::addPhotos() {
    if (!m_selectedId || !m_picker || refuseWhileBusy())
        return;
    const QString pictures = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    m_picker->open("photos", tr("Add Photos"), {{tr("Images"), {"*.jpg", "*.jpeg", "*.png", "*.webp", "*.heic"}, {"image/*"}}},
                   true, QDir(pictures).exists() ? pictures : folder());
}

void Backend::exportReport() {
    if (!isOpen() || !m_picker || refuseWhileBusy())
        return;
    // A filtered report is named for what it holds: "Site punch list - Electrical".
    QString name = tr("%1 punch list").arg(m_name);
    if (filtered())
        name += " - " + filterDescription(m_store, m_filter).replace(" · ", ", ");
    name.replace('/', '-');
    const QString base = QFileInfo(m_store.path()).absolutePath() + "/" + name + ".pdf";
    m_picker->save("export", tr("Export Report"), base, {tr("PDF documents"), {"*.pdf"}, {"application/pdf"}});
}

void Backend::pickerSelected(const QString &purpose, const QList<QUrl> &urls) {
    QStringList paths;
    for (const auto &url : urls)
        paths << (url.isLocalFile() ? url.toLocalFile() : url.toString());
    if (paths.isEmpty())
        return;
    if (purpose == "new" && createProjectAt(paths.first()))
        importPlan();
    else if (purpose == "open")
        openProjectAt(paths.first());
    else if (purpose == "plan")
        startImport(paths.first());
    else if (purpose == "photos")
        startAddPhotos(paths);
    else if (purpose == "export")
        startExport(paths.first());
}

bool Backend::createProjectAt(const QString &path) {
    QString target = path;
    if (!target.endsWith(".corbel"))
        target += ".corbel";
    Store store;
    if (!store.create(target, QFileInfo(target).completeBaseName())) {
        setError(store.error());
        return false;
    }
    store.close();
    return openProjectAt(target);
}

bool Backend::openProjectAt(const QString &path) {
    // Opened on the side first, so a file that isn't a project leaves the
    // current one open.
    Store probe;
    if (!probe.open(path)) {
        setError(probe.error());
        return false;
    }
    probe.close();
    m_store.open(path);
    m_name = m_store.name();
    forgetImages();
    m_undo.clear();
    m_redo.clear();
    m_selectedId = 0;
    m_filter = {};
    const auto plans = m_store.plans();
    m_currentPlan = plans.isEmpty() ? 0 : plans.first().id;
    rememberFolder(m_store.path());
    QSettings().setValue("lastProject", m_store.path());
    clearError();
    clearNotice();
    emit projectChanged();
    emit currentPlanChanged();
    emit filtersChanged();
    emit historyChanged();
    refresh();
    return true;
}

void Backend::reopenLastProject() {
    const QString last = QSettings().value("lastProject").toString();
    if (!last.isEmpty() && QFileInfo::exists(last))
        openProjectAt(last);
}

bool Backend::importPlanFrom(const QString &path) {
    if (!isOpen())
        return false;
    QString error;
    const auto pages = loadPlan(path, &error);
    if (pages.isEmpty()) {
        setError(error);
        return false;
    }
    return addPlanPages(pages, path);
}

// A set of drawings takes a while to render, so the window renders it in the
// background and adds the floors when it's done, unless the project has been
// closed or swapped for another in the meantime.
void Backend::startImport(const QString &path) {
    if (!isOpen() || refuseWhileBusy())
        return;
    setBusy("Importing %1…", {QFileInfo(path).fileName()});
    const QString project = projectPath();
    using Result = QPair<QList<PlanPage>, QString>;
    // Holds the process open until the import finishes, even if the window closes.
    auto locker = std::make_shared<QEventLoopLocker>();
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, locker, path, project] {
        const Result result = watcher->result();
        watcher->deleteLater();
        clearBusy();
        if (projectPath() != project)
            return;
        if (result.first.isEmpty())
            setError(result.second);
        else
            addPlanPages(result.first, path);
    });
    watcher->setFuture(QtConcurrent::run([path] {
        QString error;
        const auto pages = loadPlan(path, &error);
        return Result(pages, error);
    }));
}

bool Backend::addPlanPages(const QList<PlanPage> &pages, const QString &path) {
    int first = 0;
    Change change;
    QString failure;
    for (const auto &page : pages) {
        const int id = m_store.addPlan(page.name, page.png, page.size);
        if (!id) {
            failure = m_store.error();
            break;
        }
        first = first ? first : id;
        change.append({true, id, {}, m_store.planSnapshot(id, true)});
    }
    // A later page failing must not look like a complete import, and must not
    // leave the floors it did store.
    if (!failure.isEmpty()) {
        for (const auto &step : change)
            m_store.removePlan(step.id);
        setError(failure);
        refresh();
        return false;
    }
    if (!change.isEmpty())
        push(change);
    forgetImages();
    rememberFolder(path);
    if (first) {
        clearError();
        m_currentPlan = first;
        // A floor filter would keep showing the previous floor's list.
        if (m_filter.floor) {
            m_filter.floor = 0;
            emit filtersChanged();
        }
        emit currentPlanChanged();
    }
    refresh();
    return first != 0;
}

void Backend::setBusy(const char *source, const QStringList &args, int n) {
    m_busy = source ? phrase(source, args, n) : Message{};
    emit busyChanged();
}

void Backend::clearBusy() { setBusy(nullptr); }

namespace {
Backend::LoadedPhoto readPhoto(const QString &path) {
    QString error;
    const QByteArray jpeg = loadPhoto(path, &error);
    return {QFileInfo(path).fileName(), jpeg, error};
}
}

bool Backend::addPhotosFrom(const QStringList &paths) {
    QList<LoadedPhoto> photos;
    for (const auto &path : paths)
        photos << readPhoto(path);
    return addLoadedPhotos(m_selectedId, paths, photos);
}

// Phone photos take a moment each to shrink, so the window shrinks them on
// every core in the background, then adds them to the item they were picked
// for, if it's still there.
void Backend::startAddPhotos(const QStringList &paths) {
    const int id = m_selectedId;
    if (!id || refuseWhileBusy())
        return;
    setBusy("Adding %n photos…", {}, paths.size());
    const QString project = projectPath();
    auto locker = std::make_shared<QEventLoopLocker>();
    auto *watcher = new QFutureWatcher<LoadedPhoto>(this);
    connect(watcher, &QFutureWatcher<LoadedPhoto>::finished, this, [this, watcher, locker, paths, project, id] {
        const QList<LoadedPhoto> photos = watcher->future().results();
        watcher->deleteLater();
        clearBusy();
        if (projectPath() == project && m_store.item(id).id)
            addLoadedPhotos(id, paths, photos);
    });
    watcher->setFuture(QtConcurrent::mapped(paths, readPhoto));
}

bool Backend::addLoadedPhotos(int id, const QStringList &paths, const QList<LoadedPhoto> &photos) {
    if (!id)
        return false;
    const QVariantMap before = m_store.snapshot(id, true);
    QStringList failures;
    for (const auto &photo : photos)
        if (photo.jpeg.isEmpty() || !m_store.addPhoto(id, photo.name, photo.jpeg))
            failures << (photo.error.isEmpty() ? m_store.error() : photo.error);
    if (!paths.isEmpty())
        rememberFolder(paths.first());
    record(id, before, true);
    if (failures.isEmpty())
        clearError();
    else
        setError(failures.join("\n"));
    refresh();
    return failures.isEmpty();
}

// A report with many photos takes a while to write, so the window writes it
// in the background, reading the project through a connection of its own.
void Backend::startExport(const QString &path) {
    if (!isOpen() || refuseWhileBusy())
        return;
    QString target = path;
    if (!target.endsWith(".pdf", Qt::CaseInsensitive))
        target += ".pdf";
    setBusy("Exporting %1…", {QFileInfo(target).fileName()});
    auto locker = std::make_shared<QEventLoopLocker>();
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, locker, target] {
        const QString error = watcher->result();
        watcher->deleteLater();
        clearBusy();
        if (!error.isEmpty()) {
            setError(error);
            return;
        }
        clearError();
        m_lastExport = target;
        setNotice("Report saved to %1", {QFileInfo(target).fileName()});
    });
    watcher->setFuture(QtConcurrent::run([project = projectPath(), target, filter = m_filter] {
        Store store;
        QString error;
        if (!store.open(project))
            return store.error();
        return writeReport(store, target, filter, &error) ? QString() : error;
    }));
}

bool Backend::exportReportTo(const QString &path) {
    if (!isOpen())
        return false;
    QString target = path;
    if (!target.endsWith(".pdf", Qt::CaseInsensitive))
        target += ".pdf";
    QString error;
    if (!writeReport(m_store, target, m_filter, &error)) {
        setError(error);
        return false;
    }
    clearError();
    m_lastExport = target;
    setNotice("Report saved to %1", {QFileInfo(target).fileName()});
    return true;
}

void Backend::openExport() {
    if (!m_lastExport.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_lastExport));
}

int Backend::addItem(double x, double y) {
    if (!isOpen() || !m_currentPlan)
        return 0;
    Item item;
    item.planId = m_currentPlan;
    item.number = m_store.nextNumber();
    item.x = qBound(0.0, x, 1.0);
    item.y = qBound(0.0, y, 1.0);
    item.trade = m_filter.trade;
    item.assignee = m_filter.assignee;
    item.created = QDateTime::currentDateTime();
    const int id = m_store.insertItem(item);
    if (!id) {
        setError(m_store.message());
        return 0;
    }
    record(id, {}, false);
    m_selectedId = id;
    refresh();
    emit itemAdded(id);
    return id;
}

void Backend::setField(int id, const QString &field, const QVariant &value) {
    Item item = m_store.item(id);
    if (!item.id)
        return;
    const QVariantMap before = m_store.snapshot(id, false);
    if (field == "title") item.title = value.toString().trimmed();
    else if (field == "trade") item.trade = value.toString().trimmed();
    else if (field == "assignee") item.assignee = value.toString().trimmed();
    else if (field == "notes") item.notes = value.toString();
    else if (field == "status") item.status = qBound(0, value.toInt(), 2);
    else if (field == "due") item.due = value.toDate();
    else return;
    if (Store::itemToMap(item) == Store::itemToMap(Store::itemFromMap(before)))
        return;
    if (!m_store.updateItem(item)) {
        setError(m_store.message());
        return;
    }
    record(id, before, false);
    refresh();
}

void Backend::moveItem(int id, double x, double y) {
    Item item = m_store.item(id);
    if (!item.id)
        return;
    const QVariantMap before = m_store.snapshot(id, false);
    item.x = qBound(0.0, x, 1.0);
    item.y = qBound(0.0, y, 1.0);
    if (!m_store.updateItem(item)) {
        setError(m_store.message());
        return;
    }
    record(id, before, false);
    refresh();
}

void Backend::removeItem(int id) {
    const QVariantMap before = m_store.snapshot(id, true);
    if (before.isEmpty())
        return;
    if (!m_store.removeItem(id)) {
        setError(m_store.message());
        return;
    }
    record(id, before, true);
    if (m_selectedId == id)
        m_selectedId = 0;
    refresh();
    forgetImages();
}

void Backend::removePhoto(int photoId) {
    const int id = m_selectedId;
    const QVariantMap before = m_store.snapshot(id, true);
    if (before.isEmpty() || !m_store.removePhoto(photoId))
        return;
    record(id, before, true);
    refresh();
    forgetImages();
}

void Backend::renamePlan(int id, const QString &name) {
    const QVariantMap before = m_store.planSnapshot(id, false);
    if (before.isEmpty() || name.trimmed().isEmpty() || name.trimmed() == before.value("name"))
        return;
    if (!m_store.renamePlan(id, name.trimmed())) {
        setError(m_store.message());
        return;
    }
    push({{true, id, before, m_store.planSnapshot(id, false)}});
    refresh();
}

// The floor goes with its items and their photos, all of it undoable.
void Backend::removePlan(int id) {
    const QVariantMap before = m_store.planSnapshot(id, true);
    if (before.isEmpty())
        return;
    if (!m_store.removePlan(id)) {
        setError(m_store.message());
        return;
    }
    push({{true, id, before, {}}});
    for (const auto &value : before.value("items").toList())
        if (value.toMap().value("id").toInt() == m_selectedId)
            m_selectedId = 0;
    showPlan(m_currentPlan);
    refresh();
    forgetImages();
}

void Backend::select(int id) {
    if (id == m_selectedId)
        return;
    m_selectedId = id;
    for (const auto &item : m_all)
        if (item.id == id && item.planId != m_currentPlan) {
            m_currentPlan = item.planId;
            emit currentPlanChanged();
        }
    regroup();
}

// Steps through the list as it is filtered, for the arrow keys.
void Backend::selectRelative(int step) {
    const int count = m_items.rowCount();
    if (!count)
        return;
    const int index = m_items.indexOf(m_selectedId);
    const int next = index < 0 ? (step > 0 ? 0 : count - 1) : qBound(0, index + step, count - 1);
    select(m_items.data(m_items.index(next), ItemModel::IdRole).toInt());
}

void Backend::record(int id, const QVariantMap &before, bool withPhotos) {
    push({{false, id, before, m_store.snapshot(id, withPhotos)}});
}

void Backend::push(const Change &change) {
    m_undo.append(change);
    while (m_undo.size() > UndoLimit)
        m_undo.removeFirst();
    m_redo.clear();
    emit historyChanged();
}

void Backend::forgetImages() {
    // SQLite reuses the ids of deleted rows, so cached pictures are dropped
    // whenever a plan or photo goes away rather than shown for a newcomer.
    {
        QMutexLocker lock(&m_cacheLock);
        ++m_generation;
        m_planCache.clear();
    }
    emit imagesChanged();
}

void Backend::apply(const Change &change, bool forward) {
    // Steps are undone in the reverse of the order they were done.
    int landed = 0, landedPlan = 0;
    for (int i = 0; i < change.size(); ++i) {
        const Step &step = change[forward ? i : change.size() - 1 - i];
        const QVariantMap &state = forward ? step.after : step.before;
        const bool ok = step.plan ? m_store.restorePlan(step.id, state) : m_store.restore(step.id, state);
        if (!ok) {
            setError(m_store.message());
            break;
        }
        if (step.plan)
            landedPlan = state.isEmpty() ? landedPlan : step.id;
        else
            landed = step.id;
    }

    // Land on what changed, so the undo is visible.
    const Item item = m_store.item(landed);
    m_selectedId = item.id;
    showPlan(item.id ? item.planId : landedPlan ? landedPlan : m_currentPlan);
    refresh();
    forgetImages();
}

// Shows a floor, or the first one when it is gone, and drops a floor filter
// for a floor that no longer exists.
void Backend::showPlan(int id) {
    if (!m_store.plan(id).id) {
        const auto plans = m_store.plans();
        id = plans.isEmpty() ? 0 : plans.first().id;
    }
    if (m_filter.floor && !m_store.plan(m_filter.floor).id) {
        m_filter.floor = 0;
        emit filtersChanged();
    }
    if (id != m_currentPlan) {
        m_currentPlan = id;
        emit currentPlanChanged();
    }
}

void Backend::undo() {
    if (m_undo.isEmpty())
        return;
    const Change change = m_undo.takeLast();
    m_redo.append(change);
    apply(change, false);
    emit historyChanged();
}

void Backend::redo() {
    if (m_redo.isEmpty())
        return;
    const Change change = m_redo.takeLast();
    m_undo.append(change);
    while (m_undo.size() > UndoLimit)
        m_undo.removeFirst();
    apply(change, true);
    emit historyChanged();
}

void Backend::setError(const QString &message) {
    Message literal;
    literal.literal = message;
    setError(literal);
}

void Backend::setError(const Message &message) {
    if (message.context == m_error.context && message.source == m_error.source && message.args == m_error.args &&
        message.n == m_error.n && message.literal == m_error.literal)
        return;
    m_error = message;
    emit errorChanged();
}

void Backend::clearError() { setError(Message{}); }

void Backend::setNotice(const char *source, const QStringList &args) {
    const Message message = source ? phrase(source, args) : Message{};
    if (message.source == m_notice.source && message.args == m_notice.args && message.literal == m_notice.literal &&
        message.context == m_notice.context)
        return;
    m_notice = message;
    emit noticeChanged();
}

void Backend::setNotice(const QString &message) {
    Message literal;
    literal.literal = message;
    if (!m_notice.source && literal.literal == m_notice.literal)
        return;
    m_notice = literal;
    emit noticeChanged();
}

void Backend::clearNotice() { setNotice(static_cast<const char *>(nullptr)); }

void Backend::retranslate() {
    emit itemsChanged();
    emit errorChanged();
    emit noticeChanged();
    emit busyChanged();
}

ProjectImageProvider::ProjectImageProvider(Backend *backend, bool photos)
    : QQuickImageProvider(QQuickImageProvider::Image), m_backend(backend), m_photos(photos) {}

QImage ProjectImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    const int generation = id.section('/', 0, 0).toInt();
    const int key = id.section('/', 1, 1).toInt();
    // The URL's generation is the project this request was for. A late request
    // must not read another project's row that reused the id.
    if (generation != m_backend->generation())
        return {};
    const QImage image = m_photos ? m_backend->photoImage(key, requestedSize) : m_backend->planImage(key);
    if (size)
        *size = image.size();
    return image;
}
