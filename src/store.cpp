#include "store.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QMutexLocker>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

namespace {
constexpr int SchemaVersion = 1;

QSqlDatabase database(const QString &connection) { return QSqlDatabase::database(connection, false); }

Item readItem(const QSqlQuery &query) {
    Item item;
    item.id = query.value("id").toInt();
    item.planId = query.value("plan_id").toInt();
    item.number = query.value("number").toInt();
    item.title = query.value("title").toString();
    item.trade = query.value("trade").toString();
    item.assignee = query.value("assignee").toString();
    item.notes = query.value("notes").toString();
    item.due = QDate::fromString(query.value("due").toString(), Qt::ISODate);
    item.status = query.value("status").toInt();
    item.x = query.value("x").toDouble();
    item.y = query.value("y").toDouble();
    item.created = QDateTime::fromString(query.value("created").toString(), Qt::ISODate);
    return item;
}

void bindItem(QSqlQuery &query, const Item &item) {
    query.bindValue(":plan_id", item.planId);
    query.bindValue(":number", item.number);
    query.bindValue(":title", item.title);
    query.bindValue(":trade", item.trade);
    query.bindValue(":assignee", item.assignee);
    query.bindValue(":notes", item.notes);
    query.bindValue(":due", item.due.isValid() ? item.due.toString(Qt::ISODate) : QString());
    query.bindValue(":status", item.status);
    query.bindValue(":x", item.x);
    query.bindValue(":y", item.y);
    query.bindValue(":created", item.created.toString(Qt::ISODate));
}
}

QString Message::text() const {
    if (!source)
        return literal;
    QString translated = QCoreApplication::translate(context, source, nullptr, n);
    // QCoreApplication::translate picks the plural form but leaves %n in place.
    if (n >= 0)
        translated.replace(QLatin1String("%n"), QLocale().toString(n));
    switch (args.size()) {
    case 0: return translated;
    case 1: return translated.arg(args.at(0));
    case 2: return translated.arg(args.at(0), args.at(1));
    default: return translated.arg(args.at(0), args.at(1), args.at(2));
    }
}

Store::Store() = default;

Store::~Store() { close(); }

bool Store::isOpen() const {
    QMutexLocker lock(&m_mutex);
    return !m_connection.isEmpty();
}

QString Store::path() const {
    QMutexLocker lock(&m_mutex);
    return m_path;
}

QString Store::error() const {
    QMutexLocker lock(&m_mutex);
    return m_message.text();
}

Message Store::message() const {
    QMutexLocker lock(&m_mutex);
    return m_message;
}

bool Store::failSource(const char *source, const QStringList &args) const {
    m_message = {};
    m_message.source = source;
    m_message.args = args;
    return false;
}

bool Store::failLiteral(const QString &literal) const {
    m_message = {};
    m_message.literal = literal;
    return false;
}

bool Store::connect(const QString &path) {
    close();
    const QString connection = "corbel-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
    db.setDatabaseName(path);
    if (!db.open()) {
        const QString message = db.lastError().text();
        db = {};
        QSqlDatabase::removeDatabase(connection);
        return failSource("Could not open %1: %2", {path, message});
    }
    m_connection = connection;
    m_path = QFileInfo(path).absoluteFilePath();
    QSqlQuery pragma(db);
    pragma.exec("PRAGMA foreign_keys = ON");
    // A report reads the file on another connection while the window writes.
    // Waiting beats failing with "database is locked". WAL is not used: a
    // project has to stay one file that can be copied.
    pragma.exec("PRAGMA busy_timeout = 5000");
    return true;
}

void Store::close() {
    QMutexLocker lock(&m_mutex);
    if (m_connection.isEmpty())
        return;
    {
        auto db = database(m_connection);
        db.close();
    }
    QSqlDatabase::removeDatabase(m_connection);
    m_connection.clear();
    m_path.clear();
}

bool Store::create(const QString &path, const QString &name) {
    QMutexLocker lock(&m_mutex);
    if (QFileInfo::exists(path))
        return failSource("%1 already exists.", {path});
    if (!connect(path))
        return false;
    auto db = database(m_connection);
    db.transaction();
    QSqlQuery query(db);
    const QStringList schema = {
        "CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT)",
        "CREATE TABLE plans (id INTEGER PRIMARY KEY, name TEXT NOT NULL, width INTEGER, height INTEGER,"
        " image BLOB NOT NULL, position INTEGER NOT NULL)",
        "CREATE TABLE items (id INTEGER PRIMARY KEY, plan_id INTEGER NOT NULL REFERENCES plans(id),"
        " number INTEGER NOT NULL, title TEXT, trade TEXT, assignee TEXT, notes TEXT, due TEXT,"
        " status INTEGER NOT NULL DEFAULT 0, x REAL, y REAL, created TEXT)",
        "CREATE TABLE photos (id INTEGER PRIMARY KEY, item_id INTEGER NOT NULL REFERENCES items(id),"
        " name TEXT, data BLOB NOT NULL)",
        QString("PRAGMA user_version = %1").arg(SchemaVersion),
    };
    for (const auto &statement : schema)
        if (!query.exec(statement)) {
            const QString message = query.lastError().text();
            db.rollback();
            close();
            QFile::remove(path);
            return failSource("Could not create %1: %2", {path, message});
        }
    db.commit();
    return setName(name);
}

bool Store::open(const QString &path) {
    QMutexLocker lock(&m_mutex);
    if (!QFileInfo(path).isFile())
        return failSource("%1 does not exist.", {path});
    if (!connect(path))
        return false;
    QSqlQuery query(database(m_connection));
    if (!query.exec("PRAGMA user_version") || !query.next() || query.value(0).toInt() < 1) {
        close();
        return failSource("%1 is not a Corbel project.", {path});
    }
    if (query.value(0).toInt() > SchemaVersion) {
        close();
        return failSource("%1 was made by a newer Corbel.", {path});
    }
    return true;
}

QString Store::name() const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.exec("SELECT value FROM meta WHERE key = 'name'");
    return query.next() ? query.value(0).toString() : QFileInfo(m_path).completeBaseName();
}

bool Store::setName(const QString &name) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("INSERT OR REPLACE INTO meta (key, value) VALUES ('name', :name)");
    query.bindValue(":name", name);
    return query.exec() || failLiteral(query.lastError().text());
}

QList<Plan> Store::plans() const {
    QMutexLocker lock(&m_mutex);
    QList<Plan> plans;
    QSqlQuery query(database(m_connection));
    query.exec("SELECT id, name, width, height FROM plans ORDER BY position, id");
    while (query.next())
        plans << Plan{query.value(0).toInt(), query.value(1).toString(), query.value(2).toInt(),
                      query.value(3).toInt()};
    return plans;
}

Plan Store::plan(int id) const {
    QMutexLocker lock(&m_mutex);
    for (const auto &plan : plans())
        if (plan.id == id)
            return plan;
    return {};
}

int Store::addPlan(const QString &name, const QImage &image) {
    QMutexLocker lock(&m_mutex);
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (image.isNull() || !image.save(&buffer, "PNG")) {
        failSource("The plan could not be stored.");
        return 0;
    }
    return addPlan(name, png, image.size());
}

int Store::addPlan(const QString &name, const QByteArray &png, const QSize &size) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("INSERT INTO plans (name, width, height, image, position)"
                  " VALUES (:name, :width, :height, :image, (SELECT IFNULL(MAX(position), 0) + 1 FROM plans))");
    query.bindValue(":name", name);
    query.bindValue(":width", size.width());
    query.bindValue(":height", size.height());
    query.bindValue(":image", png);
    if (!query.exec()) {
        failLiteral(query.lastError().text());
        return 0;
    }
    return query.lastInsertId().toInt();
}

bool Store::renamePlan(int id, const QString &name) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("UPDATE plans SET name = :name WHERE id = :id");
    query.bindValue(":name", name);
    query.bindValue(":id", id);
    return query.exec() || failLiteral(query.lastError().text());
}

QImage Store::planImage(int id) const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("SELECT image FROM plans WHERE id = :id");
    query.bindValue(":id", id);
    if (!query.exec() || !query.next())
        return {};
    return QImage::fromData(query.value(0).toByteArray(), "PNG");
}

QList<Item> Store::items() const {
    QMutexLocker lock(&m_mutex);
    QList<Item> items;
    QSqlQuery query(database(m_connection));
    query.exec("SELECT * FROM items ORDER BY number");
    while (query.next())
        items << readItem(query);
    return items;
}

Item Store::item(int id) const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("SELECT * FROM items WHERE id = :id");
    query.bindValue(":id", id);
    if (!query.exec() || !query.next())
        return {};
    return readItem(query);
}

int Store::nextNumber() const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.exec("SELECT IFNULL(MAX(number), 0) + 1 FROM items");
    return query.next() ? query.value(0).toInt() : 1;
}

int Store::insertItem(const Item &item) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare(QString("INSERT INTO items (%1plan_id, number, title, trade, assignee, notes, due, status, x, y, created)"
                          " VALUES (%2:plan_id, :number, :title, :trade, :assignee, :notes, :due, :status, :x, :y, :created)")
                      .arg(item.id ? "id, " : "", item.id ? ":id, " : ""));
    if (item.id)
        query.bindValue(":id", item.id);
    bindItem(query, item);
    if (!query.exec()) {
        failLiteral(query.lastError().text());
        return 0;
    }
    return item.id ? item.id : query.lastInsertId().toInt();
}

bool Store::updateItem(const Item &item) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("UPDATE items SET plan_id = :plan_id, number = :number, title = :title, trade = :trade,"
                  " assignee = :assignee, notes = :notes, due = :due, status = :status, x = :x, y = :y,"
                  " created = :created WHERE id = :id");
    bindItem(query, item);
    query.bindValue(":id", item.id);
    return query.exec() || failLiteral(query.lastError().text());
}

bool Store::removeItem(int id) {
    QMutexLocker lock(&m_mutex);
    auto db = database(m_connection);
    db.transaction();
    if (!deleteItemRows(id)) {
        db.rollback();
        return false;
    }
    return db.commit();
}

// Without a transaction of its own, so restore() can use it inside one.
bool Store::deleteItemRows(int id) {
    QSqlQuery query(database(m_connection));
    query.prepare("DELETE FROM photos WHERE item_id = :id");
    query.bindValue(":id", id);
    bool ok = query.exec();
    query.prepare("DELETE FROM items WHERE id = :id");
    query.bindValue(":id", id);
    ok = ok && query.exec();
    return ok || failLiteral(query.lastError().text());
}

QHash<int, int> Store::photoCounts() const {
    QMutexLocker lock(&m_mutex);
    QHash<int, int> counts;
    QSqlQuery query(database(m_connection));
    query.exec("SELECT item_id, COUNT(*) FROM photos GROUP BY item_id");
    while (query.next())
        counts.insert(query.value(0).toInt(), query.value(1).toInt());
    return counts;
}

QList<Photo> Store::photos(int itemId) const {
    QMutexLocker lock(&m_mutex);
    QList<Photo> photos;
    QSqlQuery query(database(m_connection));
    query.prepare("SELECT id, name FROM photos WHERE item_id = :id ORDER BY id");
    query.bindValue(":id", itemId);
    query.exec();
    while (query.next())
        photos << Photo{query.value(0).toInt(), itemId, query.value(1).toString()};
    return photos;
}

QByteArray Store::photoData(int id) const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("SELECT data FROM photos WHERE id = :id");
    query.bindValue(":id", id);
    return query.exec() && query.next() ? query.value(0).toByteArray() : QByteArray();
}

int Store::addPhoto(int itemId, const QString &name, const QByteArray &jpeg, int id) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare(QString("INSERT INTO photos (%1item_id, name, data) VALUES (%2:item_id, :name, :data)")
                      .arg(id ? "id, " : "", id ? ":id, " : ""));
    if (id)
        query.bindValue(":id", id);
    query.bindValue(":item_id", itemId);
    query.bindValue(":name", name);
    query.bindValue(":data", jpeg);
    if (!query.exec()) {
        failLiteral(query.lastError().text());
        return 0;
    }
    return id ? id : query.lastInsertId().toInt();
}

bool Store::removePhoto(int id) {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare("DELETE FROM photos WHERE id = :id");
    query.bindValue(":id", id);
    return query.exec() || failLiteral(query.lastError().text());
}

QVariantMap Store::itemToMap(const Item &item) {
    return {{"id", item.id},         {"planId", item.planId},     {"number", item.number},
            {"title", item.title},   {"trade", item.trade},       {"assignee", item.assignee},
            {"notes", item.notes},   {"due", item.due},           {"status", item.status},
            {"x", item.x},           {"y", item.y},               {"created", item.created}};
}

Item Store::itemFromMap(const QVariantMap &map) {
    Item item;
    item.id = map.value("id").toInt();
    item.planId = map.value("planId").toInt();
    item.number = map.value("number").toInt();
    item.title = map.value("title").toString();
    item.trade = map.value("trade").toString();
    item.assignee = map.value("assignee").toString();
    item.notes = map.value("notes").toString();
    item.due = map.value("due").toDate();
    item.status = map.value("status").toInt();
    item.x = map.value("x").toDouble();
    item.y = map.value("y").toDouble();
    item.created = map.value("created").toDateTime();
    return item;
}

QVariantMap Store::snapshot(int id, bool withPhotos) const {
    QMutexLocker lock(&m_mutex);
    const Item found = item(id);
    if (!found.id)
        return {};
    QVariantMap map = itemToMap(found);
    if (withPhotos) {
        QVariantList photos;
        for (const auto &photo : this->photos(id))
            photos << QVariantMap{{"id", photo.id}, {"name", photo.name}, {"data", photoData(photo.id)}};
        map.insert("photos", photos);
    }
    return map;
}

bool Store::restore(int id, const QVariantMap &snapshot) {
    QMutexLocker lock(&m_mutex);
    auto db = database(m_connection);
    db.transaction();
    if (!restoreItemRows(id, snapshot)) {
        db.rollback();
        return false;
    }
    return db.commit();
}

// Without a transaction of its own, so a floor can bring back all its items
// inside one.
bool Store::restoreItemRows(int id, const QVariantMap &snapshot) {
    if (snapshot.isEmpty())
        return deleteItemRows(id);
    Item item = itemFromMap(snapshot);
    item.id = id;
    bool ok = this->item(id).id ? updateItem(item) : insertItem(item) == id;
    if (ok && snapshot.contains("photos")) {
        QSqlQuery query(database(m_connection));
        query.prepare("DELETE FROM photos WHERE item_id = :id");
        query.bindValue(":id", id);
        ok = query.exec();
        for (const auto &value : snapshot.value("photos").toList()) {
            const auto photo = value.toMap();
            ok = ok && addPhoto(id, photo.value("name").toString(), photo.value("data").toByteArray(),
                                photo.value("id").toInt());
        }
    }
    return ok;
}

bool Store::removePlan(int id) { return restorePlan(id, {}); }

QVariantMap Store::planSnapshot(int id, bool withContents) const {
    QMutexLocker lock(&m_mutex);
    QSqlQuery query(database(m_connection));
    query.prepare(QString("SELECT name, width, height, position%1 FROM plans WHERE id = :id")
                      .arg(withContents ? ", image" : ""));
    query.bindValue(":id", id);
    if (!query.exec() || !query.next())
        return {};
    QVariantMap map{{"id", id},
                    {"name", query.value(0).toString()},
                    {"width", query.value(1).toInt()},
                    {"height", query.value(2).toInt()},
                    {"position", query.value(3).toInt()}};
    if (withContents) {
        map.insert("image", query.value(4).toByteArray());
        QVariantList items;
        for (const auto &item : this->items())
            if (item.planId == id)
                items << snapshot(item.id, true);
        map.insert("items", items);
    }
    return map;
}

bool Store::restorePlan(int id, const QVariantMap &snapshot) {
    QMutexLocker lock(&m_mutex);
    auto db = database(m_connection);
    db.transaction();
    QSqlQuery query(db);
    bool ok = true;
    auto giveUp = [&] {
        failLiteral(query.lastError().text());
        db.rollback();
        return false;
    };

    // A rename snapshot has no items, and must not touch them. An empty
    // snapshot deletes the floor, and a full one puts its items back.
    const bool withItems = snapshot.isEmpty() || snapshot.contains("items");
    if (withItems) {
        for (const auto &item : items())
            if (item.planId == id)
                ok = ok && deleteItemRows(item.id);
        if (!ok) {
            db.rollback();
            return false;
        }
    }

    const bool exists = plan(id).id != 0;
    if (snapshot.isEmpty()) {
        query.prepare("DELETE FROM plans WHERE id = :id");
        query.bindValue(":id", id);
        if (!query.exec())
            return giveUp();
        return db.commit();
    }

    if (exists) {
        query.prepare("UPDATE plans SET name = :name, position = :position WHERE id = :id");
    } else {
        query.prepare("INSERT INTO plans (id, name, width, height, image, position)"
                      " VALUES (:id, :name, :width, :height, :image, :position)");
        query.bindValue(":width", snapshot.value("width").toInt());
        query.bindValue(":height", snapshot.value("height").toInt());
        query.bindValue(":image", snapshot.value("image").toByteArray());
    }
    query.bindValue(":id", id);
    query.bindValue(":name", snapshot.value("name").toString());
    query.bindValue(":position", snapshot.value("position").toInt());
    if (!query.exec())
        return giveUp();

    for (const auto &value : snapshot.value("items").toList()) {
        const QVariantMap item = value.toMap();
        if (!restoreItemRows(item.value("id").toInt(), item)) {
            db.rollback();
            return false;
        }
    }
    return db.commit();
}

bool ItemFilter::matches(const Item &item) const {
    return (trade.isEmpty() || item.trade == trade) && (assignee.isEmpty() || item.assignee == assignee) &&
           (!floor || item.planId == floor) && (status < 0 || item.status == status);
}
