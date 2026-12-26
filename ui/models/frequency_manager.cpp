// The frequency manager's Qt half. ui/models/frequency_manager.h holds the
// contract and the reasons; models/memories.h and models/memory_import.h hold
// the rules.

#include "models/frequency_manager.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <unordered_set>
#include <utility>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

#include "models/engine_link.h"
#include "models/frequency_entry.h"
#include "models/mode_choice.h"
#include "models/settings.h"

namespace revenant::ui {

namespace {

// Past this an import is refused before it is read. The largest real list
// found while writing the importers, a worldwide shortwave schedule, was
// under 3 MB; this is ten times that.
constexpr qint64 kMaxImportBytes = 32LL * 1024 * 1024;

// How many deletes can be undone, newest first.
constexpr std::size_t kUndoDepth = 50;

// How many rows the import preview draws. The count above it is the whole
// file; the rows are a sample to recognise it by.
constexpr std::size_t kPreviewRows = 300;

[[nodiscard]] QString text(const std::string& value)
{
    return QString::fromStdString(value);
}

[[nodiscard]] QStringList text_list(const std::vector<std::string>& values)
{
    QStringList out;
    out.reserve(static_cast<qsizetype>(values.size()));
    for (const std::string& value : values) {
        out.append(text(value));
    }
    return out;
}

struct SortName {
    MemorySort sort;
    QLatin1StringView name;
};

constexpr SortName kSortNames[] = {
    {MemorySort::Name, QLatin1StringView("name")},
    {MemorySort::Frequency, QLatin1StringView("frequency")},
    {MemorySort::Mode, QLatin1StringView("mode")},
    {MemorySort::Tags, QLatin1StringView("tags")},
    {MemorySort::Used, QLatin1StringView("used")},
};

[[nodiscard]] QVariantMap skipped_row(const SkippedLine& line)
{
    return QVariantMap{{QStringLiteral("line"), static_cast<int>(line.line)},
                       {QStringLiteral("what"), text(line.what)},
                       {QStringLiteral("reason"), text(line.reason)}};
}

}  // namespace

FrequencyManager::FrequencyManager(EngineLink& link, Storage storage, QObject* parent)
    : QAbstractListModel(parent), link_(link), storage_(std::move(storage))
{
    load();
    refresh();
    // A smoke run has no file, and its setting stays at the default rather
    // than reading a developer's.
    if (!storage_.path.isEmpty()) {
        remember_per_band_ = QSettings().value(settings::kRememberPerBand, false).toBool();
    }
    preset_save_ = new QTimer(this);
    preset_save_->setSingleShot(true);
    preset_save_->setInterval(2000);
    connect(preset_save_, &QTimer::timeout, this, [this] { save(); });

    // A look is one question to the file system. A QFileSystemWatcher would
    // follow the file that a writer has just renamed another one over.
    if (may_write_) {
        watch_ = new QTimer(this);
        watch_->setInterval(1000);
        connect(watch_, &QTimer::timeout, this, &FrequencyManager::look);
        watch_->start();
    }

    // The focused receiver is the one presets are taken from and put on.
    connect(&link_, &EngineLink::receiverChanged, this,
            [this] { noteReceiverSetup(link_.receiverSetup()); });
    connect(this, &FrequencyManager::presetForTune, &link_, &EngineLink::applyPreset);
}

// ---------------------------------------------------------------------------
// Notch and filter presets
// ---------------------------------------------------------------------------

void FrequencyManager::setRememberPerBand(bool on)
{
    if (on == remember_per_band_) {
        return;
    }
    remember_per_band_ = on;
    if (storage_.writable) {
        QSettings().setValue(settings::kRememberPerBand, on);
    }
    // Switching on mid-band should file what is on the receiver now, not
    // treat the next change as a tune.
    current_band_key_.clear();
    emit presetSettingChanged();
}

NotchSetup FrequencyManager::setup_from_map(const QVariantMap& map)
{
    NotchSetup setup;
    setup.auto_notch = map.value(QStringLiteral("autoNotch")).toBool();
    const QVariantList list = map.value(QStringLiteral("notches")).toList();
    const qsizetype count = std::min<qsizetype>(list.size(), static_cast<qsizetype>(kPresetNotches));
    for (qsizetype i = 0; i < count; ++i) {
        const QVariantMap item = list[i].toMap();
        NotchPreset& notch = setup.notches[static_cast<std::size_t>(i)];
        notch.enabled = item.value(QStringLiteral("enabled")).toBool();
        notch.hz = item.value(QStringLiteral("hz"), 1000).toLongLong();
        notch.depth_db = item.value(QStringLiteral("depthDb"), 40.0).toDouble();
        notch.width_hz = item.value(QStringLiteral("widthHz"), 100).toLongLong();
    }
    return clamped_setup(setup);
}

QVariantMap FrequencyManager::preset_map(std::int64_t hz, const std::string& mode,
                                         std::int32_t low, std::int32_t high,
                                         const NotchSetup& setup, const QString& source)
{
    QVariantList notches;
    for (const NotchPreset& notch : setup.notches) {
        notches.append(QVariantMap{
            {QStringLiteral("enabled"), notch.enabled},
            {QStringLiteral("hz"), static_cast<qlonglong>(notch.hz)},
            {QStringLiteral("depthDb"), notch.depth_db},
            {QStringLiteral("widthHz"), static_cast<qlonglong>(notch.width_hz)},
        });
    }
    return QVariantMap{
        {QStringLiteral("hz"), static_cast<double>(hz)},
        {QStringLiteral("mode"), text(mode)},
        {QStringLiteral("low"), low},
        {QStringLiteral("high"), high},
        {QStringLiteral("autoNotch"), setup.auto_notch},
        {QStringLiteral("notches"), notches},
        {QStringLiteral("source"), source},
    };
}

void FrequencyManager::noteReceiverSetup(const QVariantMap& map)
{
    const NotchSetup setup = setup_from_map(map);
    current_setup_ = setup;
    if (!remember_per_band_) {
        return;
    }
    const auto hz = static_cast<std::int64_t>(std::llround(map.value(QStringLiteral("hz")).toDouble()));
    const std::string mode = map.value(QStringLiteral("mode")).toString().toStdString();
    if (hz <= 0 || mode.empty()) {
        return;
    }
    const std::string key = band_preset_key(mode, hz, ~0u);
    const auto low = static_cast<std::int32_t>(map.value(QStringLiteral("low")).toInt());
    const auto high = static_cast<std::int32_t>(map.value(QStringLiteral("high")).toInt());
    if (key != current_band_key_) {
        const bool first = current_band_key_.empty();
        current_band_key_ = key;
        // The first call after start or after switching on is not a tune:
        // there is no previous band whose setup this could be.
        if (!first) {
            if (const BandPreset* preset = find_band_preset(book_, key); preset != nullptr) {
                emit presetForTune(preset_map(hz, mode, preset->passband_low,
                                              preset->passband_high, preset->setup,
                                              QStringLiteral("band")));
            }
            return;
        }
    }
    if (remember_band_preset(book_, key, low, high, setup, now())) {
        preset_save_->start();
    }
}

QString FrequencyManager::defaultPath()
{
    // The gateway's answer too, so the two cannot name different files.
    return QDir::fromNativeSeparators(QString::fromStdWString(default_memory_path().wstring()));
}

std::int64_t FrequencyManager::now()
{
    return QDateTime::currentSecsSinceEpoch();
}

QString FrequencyManager::local_path(const QString& location)
{
    const QString trimmed = location.trimmed();
    if (trimmed.startsWith(QLatin1StringView("file:"))) {
        return QUrl(trimmed).toLocalFile();
    }
    return trimmed;
}

// ---------------------------------------------------------------------------
// The file
// ---------------------------------------------------------------------------

std::filesystem::path FrequencyManager::file() const
{
    return std::filesystem::path(storage_.path.toStdWString());
}

void FrequencyManager::set_fault(const QString& fault, bool writable)
{
    if (fault != fault_ || writable != storage_.writable) {
        fault_ = fault;
        storage_.writable = writable;
        emit statusChanged();
    }
}

void FrequencyManager::unreadable(const Error& error)
{
    set_fault(QStringLiteral("%1 could not be read, so nothing will be written to it: %2")
                  .arg(storage_.path, text(error.message)),
              false);
}

void FrequencyManager::note_skipped(const std::vector<SkippedLine>& skipped)
{
    if (!skipped.empty()) {
        say(QStringLiteral("%1 entries in the file were not loaded; the first: %2")
                .arg(skipped.size())
                .arg(text(skipped.front().what + ": " + skipped.front().reason)));
    }
}

void FrequencyManager::load()
{
    may_write_ = storage_.writable && !storage_.path.isEmpty();
    if (storage_.path.isEmpty()) {
        storage_.writable = false;
        return;
    }
    seen_ = memory_file_stamp(file());
    auto loaded = read_memory_file(file());
    if (!loaded) {
        unreadable(loaded.error());
        return;
    }
    book_ = std::move(loaded->book);
    never_reuse_ids(book_, std::chrono::system_clock::now());
    base_ = book_;
    file_revision_ = loaded->revision;
    note_skipped(loaded->skipped);
    if (storage_.migrate && (!loaded->exists || loaded->bookmarks_pending)) {
        bring_bookmarks(loaded->exists);
    }
}

void FrequencyManager::bring_bookmarks(bool into_file)
{
    // THE BOOKMARK LIST, BROUGHT ACROSS ONCE. Only when no desktop has made the
    // memory file yet, so it happens on the first run of this version and never
    // again, and the registry value is left as it was: an older client run
    // after this one still has its list. models/memories.h, migrate_bookmarks,
    // has the rule for what crosses. Into a file the gateway made, only what is
    // not there already.
    const QString stored = QSettings().value(settings::kBookmarks).toString();
    const Migration migration = migrate_bookmarks(stored.toStdString());
    if (migration.memories.empty() && migration.skipped.empty()) {
        return;
    }
    std::size_t brought = 0;
    for (Memory memory : migration.memories) {
        if (into_file && duplicate_of(book_, memory.freq_hz, memory.name) != nullptr) {
            continue;
        }
        memory.id = book_.next_id++;
        book_.memories.push_back(std::move(memory));
        ++brought;
    }
    status_ = QStringLiteral("brought %1 bookmarks across from the old list").arg(brought);
    if (!migration.skipped.empty()) {
        status_ += QStringLiteral(", and passed over %1 the old list never showed")
                       .arg(migration.skipped.size());
    }
    save();
}

FrequencyManager::Renumbered FrequencyManager::save()
{
    Renumbered out;
    if (!storage_.writable) {
        return out;
    }
    std::string why = "it keeps changing";
    for (int attempt = 0; attempt < 5; ++attempt) {
        const auto written =
            write_memory_file(file(), book_, file_revision_,
                              {.bookmarks_pending = false, .importing = import_unsaved_});
        if (written) {
            // seen_ stays, so that look() reads the file once more: another
            // writer may have followed at once.
            base_ = book_;
            file_revision_ = *written;
            changed_meanwhile_ = false;
            import_unsaved_ = false;
            set_fault({}, true);
            return out;
        }
        if (!written.error().conflict) {
            why = written.error().message;
            break;
        }
        auto theirs = read_memory_file(file());
        if (!theirs) {
            unreadable(theirs.error());
            return out;
        }
        const Renumbered moved = merge(std::move(*theirs));
        for (auto& [from, to] : out) {
            if (const auto it = moved.find(to); it != moved.end()) {
                to = it->second;
            }
        }
        out.insert(moved.begin(), moved.end());
    }
    set_fault(QStringLiteral("%1 could not be written: %2").arg(storage_.path, text(why)), true);
    return out;
}

FrequencyManager::Renumbered FrequencyManager::changed()
{
    if (taking_) {
        changed_meanwhile_ = true;
        return {};
    }
    Renumbered out = save();
    refresh();
    return out;
}

void FrequencyManager::look()
{
    if (taking_) {
        return;
    }
    const MemoryFileStamp stamp = memory_file_stamp(file());
    if (stamp == seen_) {
        return;
    }
    const auto content = read_memory_text(file());
    if (!content) {
        // seen_ stays, so the next look tries again.
        unreadable(content.error());
        return;
    }
    seen_ = stamp;
    if (content->revision == file_revision_ && storage_.writable) {
        return;
    }
    auto theirs = parse_memory_file(*content);
    if (!theirs) {
        unreadable(theirs.error());
        return;
    }
    const std::vector<SkippedLine> skipped = theirs->skipped;
    const bool mended = !storage_.writable;
    merge(std::move(*theirs));
    set_fault({}, true);
    note_skipped(skipped);
    // What was changed while the file could not be written, or by the panel in
    // answer to the new list.
    if (mended || changed_meanwhile_) {
        changed();
    }
}

FrequencyManager::Renumbered FrequencyManager::merge(MemoryFile theirs)
{
    if (!theirs.exists) {
        // Somebody took the file away. What is here is written whole with the
        // next change, and a file that comes back takes nothing from it.
        base_ = {};
        file_revision_ = std::string(kNoMemoryFile);
        return {};
    }
    never_reuse_ids(book_, std::chrono::system_clock::now());
    MergedBook merged = merge_books(base_, book_, theirs.book);
    for (DeletedMemory& gone : undo_) {
        follow_scan_lists(gone, book_, merged.book);
    }
    for (std::uint64_t& id : listed_) {
        if (const auto it = merged.renumbered.find(id); it != merged.renumbered.end()) {
            id = it->second;
        }
    }
    base_ = std::move(theirs.book);
    file_revision_ = std::move(theirs.revision);
    book_ = std::move(merged.book);

    // Nothing asks the model for a row before show() has put rows_ right.
    drop_unused_tags();
    taking_ = true;
    show(rows_now());
    if (pending_import_) {
        std::erase_if(pending_import_->plan.to_add, [&](const Memory& entry) {
            if (duplicate_of(book_, entry.freq_hz, entry.name) == nullptr) {
                return false;
            }
            pending_import_->plan.duplicates.push_back(
                {0, memory_label(entry), "already in the list at " + format_mhz(entry.freq_hz) + " MHz"});
            return true;
        });
        emit importChanged();
    }
    ++revision_;
    emit viewChanged();
    emit bookChanged();
    taking_ = false;
    return std::move(merged.renumbered);
}

void FrequencyManager::drop_unused_tags()
{
    selected_tags_.removeIf([&](const QString& chosen) {
        return std::none_of(book_.memories.begin(), book_.memories.end(), [&](const Memory& one) {
            return memory_has_tags(one, {chosen.toStdString()});
        });
    });
}

void FrequencyManager::say(const QString& status)
{
    status_ = status;
    emit statusChanged();
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

std::vector<std::size_t> FrequencyManager::rows_now() const
{
    std::vector<std::string> tags;
    for (const QString& tag : selected_tags_) {
        tags.push_back(tag.toStdString());
    }
    return list_memories(book_, query_.toStdString(), tags, sort_, descending_);
}

std::vector<std::uint64_t> FrequencyManager::ids_of(const std::vector<std::size_t>& rows) const
{
    std::vector<std::uint64_t> out;
    out.reserve(rows.size());
    for (const std::size_t row : rows) {
        out.push_back(book_.memories[row].id);
    }
    return out;
}

void FrequencyManager::show(const std::vector<std::size_t>& rows)
{
    std::unordered_map<std::uint64_t, std::size_t> place;
    for (std::size_t i = 0; i < book_.memories.size(); ++i) {
        place.emplace(book_.memories[i].id, i);
    }
    // Rows the panel has and this change has not told it about yet: its own
    // edit, when the file turned out to have moved on.
    rows_.clear();
    for (const std::uint64_t id : listed_) {
        const auto it = place.find(id);
        rows_.push_back(it == place.end() ? kGone : it->second);
    }

    const std::vector<std::uint64_t> wanted = ids_of(rows);
    const std::unordered_set<std::uint64_t> stays(wanted.begin(), wanted.end());
    const auto at = [](std::size_t row) { return static_cast<std::ptrdiff_t>(row); };
    // Past this many steps a new list is cheaper than following the old one.
    int steps = 200;
    for (std::size_t end = listed_.size(); end > 0 && steps > 0;) {
        if (stays.contains(listed_[end - 1])) {
            --end;
            continue;
        }
        std::size_t begin = end - 1;
        while (begin > 0 && !stays.contains(listed_[begin - 1])) {
            --begin;
        }
        beginRemoveRows({}, static_cast<int>(begin), static_cast<int>(end - 1));
        rows_.erase(rows_.begin() + at(begin), rows_.begin() + at(end));
        listed_.erase(listed_.begin() + at(begin), listed_.begin() + at(end));
        endRemoveRows();
        end = begin;
        --steps;
    }
    const std::unordered_set<std::uint64_t> held(listed_.begin(), listed_.end());
    for (std::size_t i = 0; i < wanted.size() && steps > 0; ++i) {
        if (i < listed_.size() && listed_[i] == wanted[i]) {
            continue;
        }
        --steps;
        if (held.contains(wanted[i])) {
            const auto from = static_cast<std::size_t>(
                std::find(listed_.begin() + at(i), listed_.end(), wanted[i]) - listed_.begin());
            const int row = static_cast<int>(from);
            beginMoveRows({}, row, row, {}, static_cast<int>(i));
            std::rotate(rows_.begin() + at(i), rows_.begin() + at(from),
                        rows_.begin() + at(from + 1));
            std::rotate(listed_.begin() + at(i), listed_.begin() + at(from),
                        listed_.begin() + at(from + 1));
            endMoveRows();
            continue;
        }
        std::size_t end = i + 1;
        while (end < wanted.size() && !held.contains(wanted[end])) {
            ++end;
        }
        beginInsertRows({}, static_cast<int>(i), static_cast<int>(end - 1));
        rows_.insert(rows_.begin() + at(i), rows.begin() + at(i), rows.begin() + at(end));
        listed_.insert(listed_.begin() + at(i), wanted.begin() + at(i), wanted.begin() + at(end));
        endInsertRows();
        i = end - 1;
    }
    if (listed_ != wanted) {
        beginResetModel();
        rows_ = rows;
        listed_ = wanted;
        endResetModel();
    } else if (!rows_.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(rows_.size()) - 1));
    }
}

void FrequencyManager::refresh()
{
    std::vector<std::size_t> rows = rows_now();
    listed_ = ids_of(rows);

    // The same rows in the same order is an edit, which keeps the view where
    // it is; anything else is a new list.
    if (rows == rows_) {
        if (!rows_.empty()) {
            emit dataChanged(index(0), index(static_cast<int>(rows_.size()) - 1));
        }
    } else {
        beginResetModel();
        rows_ = std::move(rows);
        endResetModel();
    }
    ++revision_;
    emit bookChanged();
}

int FrequencyManager::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(rows_.size());
}

QVariant FrequencyManager::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<std::size_t>(index.row()) >= rows_.size()) {
        return {};
    }
    const std::size_t place = rows_[static_cast<std::size_t>(index.row())];
    if (place >= book_.memories.size()) {
        return {};
    }
    const Memory& memory = book_.memories[place];
    switch (role) {
        case KeyRole: return QVariant::fromValue(static_cast<qulonglong>(memory.id));
        case NameRole: return text(memory.name);
        case LabelRole: return text(memory_label(memory));
        case FreqHzRole: return static_cast<double>(memory.freq_hz);
        case FreqTextRole: return text(format_mhz(memory.freq_hz));
        case ModeRole: return text(memory.mode);
        case ModeLabelRole: {
            const std::string_view label = mode_label(memory.mode);
            return QString::fromUtf8(label.data(), static_cast<qsizetype>(label.size()));
        }
        case TagsRole: return text_list(memory.tags);
        case TagsTextRole: return text(join_tags(memory.tags));
        case NotesRole: return text(memory.notes);
        case GroupRole: return text(memory.group);
        case LowRole: return memory.passband_low;
        case HighRole: return memory.passband_high;
        case UsedTextRole:
            return memory.used == 0
                       ? QString()
                       : QDateTime::fromSecsSinceEpoch(memory.used).toLocalTime().toString(
                             QStringLiteral("yyyy-MM-dd HH:mm"));
        default: return {};
    }
}

QHash<int, QByteArray> FrequencyManager::roleNames() const
{
    return {{KeyRole, "key"},         {NameRole, "name"},       {LabelRole, "label"},
            {FreqHzRole, "freqHz"},   {FreqTextRole, "freqText"}, {ModeRole, "mode"},
            {ModeLabelRole, "modeLabel"}, {TagsRole, "tags"},   {TagsTextRole, "tagsText"},
            {NotesRole, "notes"},     {GroupRole, "group"},     {LowRole, "low"},
            {HighRole, "high"},       {UsedTextRole, "usedText"}};
}

void FrequencyManager::setQuery(const QString& query)
{
    if (query == query_) {
        return;
    }
    query_ = query;
    emit viewChanged();
    refresh();
}

QString FrequencyManager::sortKey() const
{
    for (const SortName& entry : kSortNames) {
        if (entry.sort == sort_) {
            return entry.name;
        }
    }
    return {};
}

void FrequencyManager::setSortKey(const QString& key)
{
    for (const SortName& entry : kSortNames) {
        if (key == entry.name && entry.sort != sort_) {
            sort_ = entry.sort;
            emit viewChanged();
            refresh();
            return;
        }
    }
}

void FrequencyManager::setDescending(bool descending)
{
    if (descending == descending_) {
        return;
    }
    descending_ = descending;
    emit viewChanged();
    refresh();
}

QVariantList FrequencyManager::tags() const
{
    QVariantList out;
    for (const TagCount& count : tag_counts(book_)) {
        const QString tag = text(count.tag);
        const bool selected = std::any_of(selected_tags_.begin(), selected_tags_.end(),
                                          [&](const QString& one) {
                                              return one.compare(tag, Qt::CaseInsensitive) == 0;
                                          });
        out.append(QVariantMap{{QStringLiteral("tag"), tag},
                               {QStringLiteral("count"), static_cast<int>(count.count)},
                               {QStringLiteral("selected"), selected}});
    }
    return out;
}

void FrequencyManager::toggleTag(const QString& tag)
{
    const auto found = std::find_if(selected_tags_.begin(), selected_tags_.end(),
                                    [&](const QString& one) {
                                        return one.compare(tag, Qt::CaseInsensitive) == 0;
                                    });
    if (found != selected_tags_.end()) {
        selected_tags_.erase(found);
    } else {
        selected_tags_.append(tag);
    }
    emit viewChanged();
    refresh();
}

void FrequencyManager::clearTags()
{
    if (selected_tags_.isEmpty()) {
        return;
    }
    selected_tags_.clear();
    emit viewChanged();
    refresh();
}

int FrequencyManager::rowOf(qulonglong key) const
{
    for (std::size_t row = 0; row < rows_.size(); ++row) {
        if (rows_[row] < book_.memories.size() && book_.memories[rows_[row]].id == key) {
            return static_cast<int>(row);
        }
    }
    return -1;
}

Memory* FrequencyManager::memory(qulonglong key)
{
    return find_memory(book_, static_cast<std::uint64_t>(key));
}

QStringList FrequencyManager::modes() const
{
    QStringList out;
    for (const ModeChoice& choice : kModeChoices) {
        out.append(QString::fromUtf8(choice.name.data(), static_cast<qsizetype>(choice.name.size())));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Saving, recalling, editing
// ---------------------------------------------------------------------------

int FrequencyManager::addFromReceiver(const QString& name)
{
    if (link_.receiverId() == 0) {
        say(QStringLiteral("no receiver to save"));
        return -1;
    }
    Memory memory;
    memory.name = name.trimmed().toStdString();
    memory.freq_hz = static_cast<std::int64_t>(std::llround(link_.receiverCenterHz()));
    memory.mode = link_.receiverDemod().toStdString();
    memory.passband_low = link_.receiverPassbandLow();
    memory.passband_high = link_.receiverPassbandHigh();
    memory.notch_setup = current_setup_;
    if (const std::string problem = memory_problem(memory); !problem.empty()) {
        say(QStringLiteral("this receiver has %1 to save").arg(text(problem)));
        return -1;
    }
    if (duplicate_of(book_, memory.freq_hz, memory.name) != nullptr) {
        say(QStringLiteral("%1 is already saved").arg(text(memory_label(memory))));
        return -1;
    }
    const std::uint64_t id = add_memory(book_, std::move(memory), now());
    say(QStringLiteral("saved %1").arg(text(memory_label(*find_memory(book_, id)))));
    const Renumbered moved = changed();
    const auto it = moved.find(id);
    return rowOf(it == moved.end() ? id : it->second);
}

bool FrequencyManager::savedNear(double hz, double tolerance_hz, int) const
{
    return memory_near(book_, static_cast<std::int64_t>(std::llround(hz)),
                       static_cast<std::int64_t>(std::llround(std::max(tolerance_hz, 0.0)))) != nullptr;
}

void FrequencyManager::recall(qulonglong key, bool new_receiver)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return;
    }
    target->used = now();
    const Memory copy = *target;
    changed();
    link_.recallPlace(static_cast<double>(copy.freq_hz), text(copy.mode), copy.passband_low,
                      copy.passband_high, text(copy.name), new_receiver);
    if (copy.notch_setup) {
        // The memory's own setup wins over the band's, so the band store
        // must not treat the change it causes as a tune.
        current_band_key_ = remember_per_band_ ? band_preset_key(copy.mode, copy.freq_hz, ~0u)
                                               : std::string();
        emit presetForTune(preset_map(copy.freq_hz, copy.mode, copy.passband_low,
                                      copy.passband_high, *copy.notch_setup,
                                      QStringLiteral("memory")));
    }
}

bool FrequencyManager::setName(qulonglong key, const QString& name)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return false;
    }
    const std::string value = name.trimmed().toStdString();
    if (value == target->name) {
        return true;
    }
    target->name = value;
    changed();
    return true;
}

bool FrequencyManager::setFrequency(qulonglong key, const QString& typed)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return false;
    }
    const auto parsed = parse_frequency(typed.toStdString(), BareNumber::Megahertz);
    if (!parsed || parsed->hertz <= 0) {
        say(QStringLiteral("\"%1\" is not a frequency").arg(typed.trimmed()));
        return false;
    }
    if (parsed->hertz == target->freq_hz) {
        return true;
    }
    target->freq_hz = parsed->hertz;
    changed();
    return true;
}

bool FrequencyManager::setMode(qulonglong key, const QString& mode)
{
    Memory* target = memory(key);
    const std::string value = mode.toStdString();
    if (target == nullptr || !memory_mode_known(value)) {
        return false;
    }
    if (value == target->mode) {
        return true;
    }
    // A mode's edges belong to it; the new mode takes its own default.
    target->mode = value;
    target->passband_low = 0;
    target->passband_high = 0;
    changed();
    return true;
}

bool FrequencyManager::setTags(qulonglong key, const QString& typed)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return false;
    }
    std::vector<std::string> tags = split_tags(typed.toStdString());
    if (tags == target->tags) {
        return true;
    }
    target->tags = std::move(tags);
    // A chip for a tag nobody carries any more would filter to nothing.
    drop_unused_tags();
    changed();
    return true;
}

bool FrequencyManager::setNotes(qulonglong key, const QString& notes)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return false;
    }
    target->notes = notes.toStdString();
    changed();
    return true;
}

bool FrequencyManager::setGroup(qulonglong key, const QString& group)
{
    Memory* target = memory(key);
    if (target == nullptr) {
        return false;
    }
    target->group = group.trimmed().toStdString();
    changed();
    return true;
}

// ---------------------------------------------------------------------------
// Delete and undo
// ---------------------------------------------------------------------------

void FrequencyManager::remove(qulonglong key)
{
    auto gone = delete_memory(book_, static_cast<std::uint64_t>(key));
    if (!gone) {
        return;
    }
    say(QStringLiteral("deleted %1").arg(text(memory_label(gone->memory))));
    undo_.push_back(std::move(*gone));
    if (undo_.size() > kUndoDepth) {
        undo_.erase(undo_.begin());
    }
    changed();
}

QString FrequencyManager::undoText() const
{
    return undo_.empty() ? QString()
                         : QStringLiteral("undo deleting %1").arg(text(memory_label(undo_.back().memory)));
}

void FrequencyManager::undo()
{
    if (undo_.empty()) {
        return;
    }
    DeletedMemory gone = std::move(undo_.back());
    undo_.pop_back();
    // Another writer may have given its number to a new memory since.
    if (find_memory(book_, gone.memory.id) != nullptr) {
        gone.memory.id = book_.next_id;
    }
    say(QStringLiteral("put back %1").arg(text(memory_label(gone.memory))));
    restore_memory(book_, std::move(gone));
    changed();
}

// ---------------------------------------------------------------------------
// Import and export
// ---------------------------------------------------------------------------

void FrequencyManager::previewImport(const QString& location)
{
    const QString path = local_path(location);
    pending_import_.reset();
    if (path.isEmpty()) {
        say(QStringLiteral("name a file to import"));
        emit importChanged();
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        say(QStringLiteral("%1 could not be opened: %2").arg(path, file.errorString()));
        emit importChanged();
        return;
    }
    if (file.size() > kMaxImportBytes) {
        say(QStringLiteral("%1 is larger than any memory list this reads").arg(path));
        emit importChanged();
        return;
    }
    const QByteArray bytes = file.readAll();
    const QString name = QFileInfo(path).fileName();
    auto result = import_memories(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())),
                                  name.toStdString());
    if (!result) {
        say(QStringLiteral("%1 was not imported: %2").arg(name, text(result.error().message)));
        emit importChanged();
        return;
    }
    PendingImport pending;
    pending.source = name;
    pending.format = result->format;
    pending.plan = plan_import(book_, *result);
    pending.skipped = std::move(result->skipped);
    pending_import_ = std::move(pending);
    emit importChanged();
}

QString FrequencyManager::importSummary() const
{
    if (!pending_import_) {
        return {};
    }
    const std::string_view format = import_format_name(pending_import_->format);
    return QStringLiteral("%1, read as %2: %3 to add, %4 already here, %5 skipped")
        .arg(pending_import_->source,
             QString::fromUtf8(format.data(), static_cast<qsizetype>(format.size())))
        .arg(pending_import_->plan.to_add.size())
        .arg(pending_import_->plan.duplicates.size())
        .arg(pending_import_->skipped.size());
}

QVariantList FrequencyManager::importAdds() const
{
    QVariantList out;
    if (!pending_import_) {
        return out;
    }
    const auto& adds = pending_import_->plan.to_add;
    for (std::size_t i = 0; i < adds.size() && i < kPreviewRows; ++i) {
        const std::string_view mode = mode_label(adds[i].mode);
        out.append(QVariantMap{
            {QStringLiteral("label"), text(memory_label(adds[i]))},
            {QStringLiteral("freqText"), text(format_mhz(adds[i].freq_hz))},
            {QStringLiteral("mode"), QString::fromUtf8(mode.data(), static_cast<qsizetype>(mode.size()))},
            {QStringLiteral("group"), text(adds[i].group)}});
    }
    return out;
}

QVariantList FrequencyManager::importSkips() const
{
    QVariantList out;
    if (!pending_import_) {
        return out;
    }
    for (const SkippedLine& line : pending_import_->skipped) {
        out.append(skipped_row(line));
    }
    for (const SkippedLine& line : pending_import_->plan.duplicates) {
        out.append(skipped_row(line));
    }
    return out;
}

void FrequencyManager::commitImport()
{
    if (!pending_import_) {
        return;
    }
    PendingImport pending = std::move(*pending_import_);
    pending_import_.reset();
    // Until a write has succeeded, so that a later save cannot carry the import
    // into the file without the copy that this one could not make.
    import_unsaved_ = true;
    const std::size_t added = apply_import(book_, std::move(pending.plan), now());
    say(QStringLiteral("imported %1 from %2").arg(added).arg(pending.source));
    emit importChanged();
    changed();
}

void FrequencyManager::cancelImport()
{
    if (!pending_import_) {
        return;
    }
    pending_import_.reset();
    emit importChanged();
}

QString FrequencyManager::suggestedExportPath(const QString& format) const
{
    const QString documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return QDir(documents).filePath(format == QLatin1StringView("chirp")
                                        ? QStringLiteral("revenant-memories.csv")
                                        : QStringLiteral("revenant-memories.json"));
}

bool FrequencyManager::exportListed(const QString& location, const QString& format)
{
    const QString path = local_path(location);
    if (path.isEmpty()) {
        say(QStringLiteral("name a file to export to"));
        return false;
    }
    std::string body;
    QString note;
    if (format == QLatin1StringView("chirp")) {
        std::vector<Memory> listed;
        listed.reserve(rows_.size());
        for (const std::size_t row : rows_) {
            listed.push_back(book_.memories[row]);
        }
        ChirpExport exported = export_chirp_csv(listed);
        body = std::move(exported.text);
        if (!exported.skipped.empty()) {
            note = QStringLiteral(", leaving out %1 CHIRP has no mode for, the first %2")
                       .arg(exported.skipped.size())
                       .arg(text(exported.skipped.front().what));
        }
    } else {
        body = export_revenant_json(book_, rows_);
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(body.data(), static_cast<qint64>(body.size())) != static_cast<qint64>(body.size()) ||
        !file.commit()) {
        say(QStringLiteral("%1 could not be written: %2").arg(path, file.errorString()));
        return false;
    }
    say(QStringLiteral("wrote %1 listed to %2%3").arg(rows_.size()).arg(path, note));
    return true;
}

// ---------------------------------------------------------------------------
// Scan lists
// ---------------------------------------------------------------------------

QVariantList FrequencyManager::scanLists() const
{
    QVariantList out;
    for (const ScanList& list : book_.scan_lists) {
        const std::int64_t size = scan_list_size(book_, list);
        QString summary;
        if (list.kind == ScanList::Kind::Range) {
            summary = QStringLiteral("%1 to %2 MHz in %3 Hz steps, %4, %5 channels")
                          .arg(text(format_mhz(list.low_hz)), text(format_mhz(list.high_hz)))
                          .arg(list.step_hz)
                          .arg(list.mode.empty() ? QStringLiteral("any mode") : text(list.mode))
                          .arg(size);
        } else {
            summary = QStringLiteral("%1 memories").arg(size);
        }
        out.append(QVariantMap{{QStringLiteral("name"), text(list.name)},
                               {QStringLiteral("kind"),
                                list.kind == ScanList::Kind::Range ? QStringLiteral("range")
                                                                   : QStringLiteral("memories")},
                               {QStringLiteral("summary"), summary},
                               {QStringLiteral("size"), static_cast<double>(size)}});
    }
    return out;
}

QString FrequencyManager::addScanListFromListed(const QString& name)
{
    ScanList list;
    list.name = name.trimmed().toStdString();
    list.kind = ScanList::Kind::Memories;
    for (const std::size_t row : rows_) {
        list.members.push_back(book_.memories[row].id);
    }
    if (list.members.empty()) {
        return QStringLiteral("nothing is listed to make a scan list of");
    }
    if (std::string problem = scan_list_problem(list); !problem.empty()) {
        return text(problem);
    }
    book_.scan_lists.push_back(std::move(list));
    say(QStringLiteral("made scan list %1").arg(name.trimmed()));
    changed();
    return {};
}

QString FrequencyManager::addScanRange(const QString& name, const QString& low, const QString& high,
                                       const QString& step, const QString& mode)
{
    const auto low_hz = parse_frequency(low.toStdString(), BareNumber::Megahertz);
    const auto high_hz = parse_frequency(high.toStdString(), BareNumber::Megahertz);
    // A step is written in hertz unless it says otherwise: "12500" and
    // "12.5k" are the same step, and "12.5" meaning megahertz would never be.
    const auto step_hz = parse_frequency(step.toStdString(), BareNumber::Hertz);
    if (!low_hz || !high_hz) {
        return QStringLiteral("both ends need to be frequencies");
    }
    if (!step_hz) {
        return QStringLiteral("the step needs to be a frequency, as 12500 or 12.5k");
    }
    ScanList list;
    list.name = name.trimmed().toStdString();
    list.kind = ScanList::Kind::Range;
    list.low_hz = low_hz->hertz;
    list.high_hz = high_hz->hertz;
    list.step_hz = step_hz->hertz;
    list.mode = mode.toStdString();
    if (std::string problem = scan_list_problem(list); !problem.empty()) {
        return text(problem);
    }
    book_.scan_lists.push_back(std::move(list));
    say(QStringLiteral("made scan list %1").arg(name.trimmed()));
    changed();
    return {};
}

void FrequencyManager::removeScanList(int index)
{
    if (index < 0 || static_cast<std::size_t>(index) >= book_.scan_lists.size()) {
        return;
    }
    book_.scan_lists.erase(book_.scan_lists.begin() + index);
    changed();
}

}  // namespace revenant::ui
