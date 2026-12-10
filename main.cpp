#include <QApplication>
#include <QCloseEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QMutex>
#include <QMutexLocker>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <QMetaObject>

class FileParser final : public QObject {
    Q_OBJECT
public:
    explicit FileParser(QObject *parent = nullptr) : QObject(parent) {}
    void reset() { QMutexLocker lock(&mutex_); cancelled_ = false; words_.clear(); }
    void cancel() { QMutexLocker lock(&mutex_); cancelled_ = true; }
    QList<QPair<QString, quint64>> topWords(int limit = 10) const {
        QMutexLocker lock(&mutex_);
        QList<QPair<QString, quint64>> result;
        for (auto it = words_.cbegin(); it != words_.cend(); ++it) result.append(qMakePair(it.key(), it.value()));
        std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.second > b.second || (a.second == b.second && a.first < b.first); });
        if (result.size() > limit) result.erase(result.begin() + limit, result.end());
        return result;
    }
signals:
    void progressChanged(int percent);
    void logMessage(const QString &message);
    void finished(bool cancelled, quint64 totalWords);
    void errorOccurred(const QString &message);
public slots:
    void parse(const QString &path) {
        const quintptr threadId = reinterpret_cast<quintptr>(QThread::currentThreadId());
        emit logMessage(tr("[WORKER] Парсер в потоке 0x%1").arg(threadId, 0, 16));
        QFileInfo info(path);
        if (!info.exists()) { emit errorOccurred(tr("Файл не найден: %1").arg(path)); emit finished(false, 0); return; }
        if (info.isDir()) { emit errorOccurred(tr("Выбран каталог, а не файл: %1").arg(path)); emit finished(false, 0); return; }
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) { emit errorOccurred(tr("Не удалось открыть файл для чтения: %1").arg(file.errorString())); emit finished(false, 0); return; }
        const qint64 size = qMax<qint64>(1, file.size());
        const QRegularExpression wordPattern(QStringLiteral("[\\p{L}\\p{N}_]+"));
        int lastPercent = -1;
        quint64 total = 0;
        while (!file.atEnd()) {
            if (isCancelled()) { emit logMessage(tr("[WORKER] Получен запрос отмены")); emit finished(true, total); return; }
            const QByteArray bytes = file.readLine();
            if (bytes.isEmpty() && file.error() != QFileDevice::NoError) { emit errorOccurred(tr("Ошибка чтения: %1").arg(file.errorString())); emit finished(false, total); return; }
            const QString line = QString::fromUtf8(bytes);
            QHash<QString, quint64> lineCounts;
            auto matches = wordPattern.globalMatch(line);
            while (matches.hasNext()) { const QString word = matches.next().captured().toCaseFolded(); ++lineCounts[word]; ++total; }
            {
                QMutexLocker lock(&mutex_);
                for (auto it = lineCounts.cbegin(); it != lineCounts.cend(); ++it) words_[it.key()] += it.value();
            }
            const int percent = qBound(0, int((file.pos() * 100) / size), 100);
            if (percent != lastPercent) { lastPercent = percent; emit progressChanged(percent); }
        }
        emit progressChanged(100);
        emit logMessage(tr("[WORKER] Обработка завершена; слов: %1").arg(total));
        emit finished(false, total);
    }
private:
    bool isCancelled() const { QMutexLocker lock(&mutex_); return cancelled_; }
    mutable QMutex mutex_;
    bool cancelled_ = false;
    QHash<QString, quint64> words_;
};

class MainWindow final : public QMainWindow {
    Q_OBJECT
public:
    MainWindow() {
        auto *root = new QWidget; auto *layout = new QVBoxLayout(root);
        auto *controls = new QHBoxLayout;
        auto *choose = new QPushButton(tr("Выбрать текстовый файл…"));
        auto *generate = new QPushButton(tr("Создать тестовый файл >10 МБ"));
        start_ = new QPushButton(tr("Запустить парсинг")); start_->setEnabled(false);
        cancel_ = new QPushButton(tr("Отмена")); cancel_->setEnabled(false);
        auto *snapshot = new QPushButton(tr("Промежуточный топ-10")); snapshot->setEnabled(false);
        controls->addWidget(choose); controls->addWidget(generate); controls->addWidget(start_); controls->addWidget(cancel_); controls->addWidget(snapshot);
        layout->addLayout(controls);
        pathLabel_ = new QLabel(tr("Файл не выбран")); pathLabel_->setWordWrap(true); layout->addWidget(pathLabel_);
        progress_ = new QProgressBar; progress_->setRange(0,100); layout->addWidget(progress_);
        output_ = new QPlainTextEdit; output_->setReadOnly(true); output_->setMaximumBlockCount(3000); layout->addWidget(output_);
        auto *theory = new QLabel(tr("Подходы: worker QObject + moveToThread() — основная модель; наследование QThread подходит для изолированного run(), а QtConcurrent::run() — для коротких независимых задач и future-based результата."));
        theory->setWordWrap(true); layout->addWidget(theory);
        setCentralWidget(root); setWindowTitle(tr("FileParserDemo — фоновый парсинг")); resize(850, 580);
        const auto guiId = reinterpret_cast<quintptr>(QThread::currentThreadId());
        appendLog(tr("[GUI] Интерфейс работает в потоке 0x%1").arg(guiId,0,16));

        thread_ = new QThread(this); worker_ = new FileParser;
        worker_->moveToThread(thread_);
        connect(choose, &QPushButton::clicked, this, &MainWindow::chooseFile);
        connect(generate, &QPushButton::clicked, this, &MainWindow::generateFile);
        connect(start_, &QPushButton::clicked, this, &MainWindow::startParsing);
        connect(cancel_, &QPushButton::clicked, this, &MainWindow::cancelParsing);
        connect(snapshot, &QPushButton::clicked, this, [this] { showTopWords(); });
        snapshot_ = snapshot;
        connect(worker_, &FileParser::progressChanged, progress_, &QProgressBar::setValue, Qt::QueuedConnection);
        connect(worker_, &FileParser::logMessage, this, &MainWindow::appendLog, Qt::QueuedConnection);
        connect(worker_, &FileParser::errorOccurred, this, [this](const QString &e) { QMessageBox::warning(this, tr("Ошибка обработки"), e); }, Qt::QueuedConnection);
        connect(worker_, &FileParser::finished, this, &MainWindow::onFinished, Qt::QueuedConnection);
        connect(thread_, &QThread::finished, worker_, &QObject::deleteLater);
        connect(thread_, &QThread::finished, thread_, &QObject::deleteLater);
        connect(thread_, &QThread::finished, this, [this] { thread_ = nullptr; worker_ = nullptr; });
        thread_->start();
        snapshot_->setEnabled(false);
    }
protected:
    void closeEvent(QCloseEvent *event) override {
        if (worker_) worker_->cancel();
        if (thread_ && thread_->isRunning()) { appendLog(tr("[SHUTDOWN] Отмена и ожидание рабочего потока…")); thread_->quit(); thread_->wait(); }
        event->accept();
    }
private slots:
    void chooseFile() {
        const QString path = QFileDialog::getOpenFileName(this, tr("Выбрать текстовый файл"), {}, tr("Текстовые файлы (*.txt *.log *.csv);;Все файлы (*)"));
        if (path.isEmpty()) return;
        QFileInfo info(path);
        if (!info.exists()) { QMessageBox::warning(this,tr("Ошибка"),tr("Файл не найден.")); return; }
        if (info.isDir()) { QMessageBox::warning(this,tr("Ошибка"),tr("Выбран каталог, а не файл.")); return; }
        path_ = path; pathLabel_->setText(path); start_->setEnabled(true); progress_->setValue(0);
    }
    void generateFile() {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
        const QString path = dir + "/sample_big.txt";
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) { QMessageBox::warning(this,tr("Ошибка записи"),file.errorString()); return; }
        const QByteArray block = QStringLiteral("Qt многопоточность парсер слова текст файл события signal slot worker thread\\n").toUtf8().repeated(128);
        const qint64 target = 12 * 1024 * 1024;
        qint64 written = 0;
        while (written < target) {
            const qint64 amount = qMin<qint64>(block.size(), target - written);
            if (file.write(block.constData(), amount) != amount) { QMessageBox::warning(this,tr("Ошибка записи"),file.errorString()); return; }
            written += amount;
        }
        file.close(); path_ = path; pathLabel_->setText(tr("Тестовый файл (%1 МБ): %2").arg(QFileInfo(path).size()/1024/1024).arg(path));
        start_->setEnabled(true); appendLog(tr("[GUI] Создан тестовый файл размером %1 байт").arg(written));
    }
    void startParsing() {
        if (!worker_ || path_.isEmpty()) return;
        progress_->setValue(0); output_->clear(); worker_->reset();
        start_->setEnabled(false); cancel_->setEnabled(true); snapshot_->setEnabled(true);
        appendLog(tr("[GUI] Парсинг отправлен в очередь рабочего потока"));
        QMetaObject::invokeMethod(worker_, "parse", Qt::QueuedConnection, Q_ARG(QString, path_));
    }
    void cancelParsing() { if (worker_) { worker_->cancel(); cancel_->setEnabled(false); appendLog(tr("[GUI] Запрошена отмена")); } }
    void showTopWords() {
        if (!worker_) return;
        const auto words = worker_->topWords(10);
        QString text = tr("Текущий снимок топ-10:\n");
        for (const auto &item : words) text += QStringLiteral("%1 — %2\n").arg(item.first).arg(item.second);
        output_->setPlainText(text);
    }
    void onFinished(bool cancelled, quint64 total) {
        cancel_->setEnabled(false); snapshot_->setEnabled(false); start_->setEnabled(!path_.isEmpty());
        if (cancelled) appendLog(tr("[GUI] Парсинг отменён; слов учтено: %1").arg(total));
        else { appendLog(tr("[GUI] Готово; всего слов: %1").arg(total)); showTopWords(); }
    }
private:
    void appendLog(const QString &line) { output_->appendPlainText(line); }
    QThread *thread_ = nullptr;
    FileParser *worker_ = nullptr;
    QString path_;
    QLabel *pathLabel_;
    QProgressBar *progress_;
    QPlainTextEdit *output_;
    QPushButton *start_, *cancel_;
    QPushButton *snapshot_;
};

int main(int argc, char *argv[]) { QApplication app(argc, argv); MainWindow window; window.show(); return app.exec(); }
#include "main.moc"
