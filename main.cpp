// ============================================================================
//  imageresizer.cpp
//  Advanced Image Resizer - single-file Qt 5.12 (Widgets) GUI frontend
//  for ImageMagick's "convert" command-line tool.
//
//  Features
//  ---------
//   * Drag & drop files or whole folders, deduplicated file queue
//   * Resize modes: percentage / fit-within / exact / fill & crop /
//     fit & pad (letterbox) / web presets (long-edge downscale)
//   * Web presets with "never enlarge" (uses ">" geometry)
//   * Format conversion: keep / JPEG / PNG / WebP / TIFF / BMP
//   * Quality slider, strip metadata, progressive JPEG, sRGB, auto-orient
//   * Advanced: resampling filter, unsharp mask, pad background color,
//     custom ImageMagick binary path (supports "convert" and "magick")
//   * Live command preview, per-file log, progress bar, cancel support
//
//  Build (qmake) - resizer.pro:
//      TEMPLATE = app
//      QT      += widgets
//      CONFIG  += c++11
//      SOURCES += imageresizer.cpp
//
//  then:  qmake && make          (Linux/macOS)
//         qmake && mingw32-make  (Windows)
//
//  The trailing '#include "imageresizer.moc"' makes qmake run moc over
//  this single translation unit, so the file MUST be named imageresizer.cpp.
// ============================================================================

#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QTextEdit>
#include <QUrl>
#include <QVBoxLayout>

// ---------------------------------------------------------------------------
// Constants & helpers
// ---------------------------------------------------------------------------
namespace {

enum ResizeMode {
    ModePercent = 0, ModeFit, ModeExact, ModeFillCrop, ModePad, ModeWebPreset
};
enum FormatIndex {
    FMT_KEEP = 0, FMT_JPG, FMT_PNG, FMT_WEBP, FMT_TIFF, FMT_BMP
};

struct WebPreset { const char *label; int edge; };
const WebPreset kWebPresets[] = {
    { "4K UHD (3840 px long edge)",              3840 },
    { "QHD (2560 px long edge)",                 2560 },
    { "Full HD (1920 px) - recommended for web", 1920 },
    { "Large (1600 px long edge)",               1600 },
    { "HD (1280 px long edge)",                  1280 },
    { "Medium (1024 px long edge)",              1024 },
    { "Small (800 px long edge)",                 800 },
    { "Tiny / email (640 px long edge)",          640 },
    { "Thumbnail (320 px long edge)",             320 }
};
const int kWebPresetCount = int(sizeof(kWebPresets) / sizeof(kWebPresets[0]));

const char *kFilters[] = {
    "(ImageMagick default)", "Lanczos", "Triangle", "Box", "Cubic",
    "Hamming", "Parzen", "Blackman", "Kaiser", "Welch", "Robidoux"
};

struct Format { const char *label; const char *ext; };
const Format kFormats[] = {
    { "Keep original", ""     },
    { "JPEG (.jpg)",   "jpg"  },
    { "PNG (.png)",    "png"  },
    { "WebP (.webp)",  "webp" },
    { "TIFF (.tif)",   "tif"  },
    { "BMP (.bmp)",    "bmp"  }
};

const char *kModeHints[] = {
    "Scale every image by the given percentage.",
    "Fit inside the box, keeping the aspect ratio. Set width or height to "
    "'auto' (0) to constrain only one side.",
    "Force exact dimensions. Warning: the aspect ratio may distort.",
    "Scale to fill the whole box, then center-crop the excess.",
    "Fit inside the box and pad the remaining space with the background color.",
    "Downscale the long edge to the preset size - perfect for web pictures. "
    "'Never enlarge' leaves smaller images untouched."
};

QStringList imageExtensions()
{
    return QStringList() << "jpg" << "jpeg" << "png" << "webp" << "bmp"
                         << "tif" << "tiff" << "gif" << "heic" << "heif"
                         << "avif" << "svg" << "jp2" << "tga" << "psd"
                         << "raw" << "cr2" << "nef" << "arw" << "dng";
}

bool isImageFile(const QString &path)
{
    return imageExtensions().contains(QFileInfo(path).suffix().toLower());
}

QString shellQuote(const QString &s)
{
    static const QRegularExpression safe("^[A-Za-z0-9._/:@=-]+$");
    if (!s.isEmpty() && safe.match(s).hasMatch())
        return s;
    QString q = s;
    q.replace("\\", "\\\\").replace("\"", "\\\"");
    return "\"" + q + "\"";
}

QString humanSize(qint64 b)
{
    if (b < 1024)                  return QString::number(b) + " B";
    if (b < 1024LL * 1024)         return QString::number(b / 1024.0, 'f', 1) + " KB";
    if (b < 1024LL * 1024 * 1024)  return QString::number(b / (1024.0 * 1024), 'f', 1) + " MB";
    return QString::number(b / (1024.0 * 1024 * 1024), 'f', 2) + " GB";
}

QString uniqueFilePath(const QString &path)
{
    if (!QFile::exists(path))
        return path;
    const QFileInfo fi(path);
    for (int i = 2; ; ++i) {
        const QString candidate = fi.absolutePath() + "/" + fi.completeBaseName()
                                + "-" + QString::number(i) + "." + fi.suffix();
        if (!QFile::exists(candidate))
            return candidate;
    }
}

bool isMagickWrapper(const QString &binaryPath)
{
    // ImageMagick 7 ships "magick"; it needs the "convert" sub-command.
    return QFileInfo(binaryPath).fileName().toLower().contains("magick");
}

bool qualityAppliesTo(const QString &outputPath, int fmtIndex)
{
    if (fmtIndex == FMT_PNG || fmtIndex == FMT_BMP)
        return false;                              // -quality is meaningless there
    if (fmtIndex == FMT_KEEP) {
        const QString e = QFileInfo(outputPath).suffix().toLower();
        return e == "jpg" || e == "jpeg" || e == "webp" || e == "tif" || e == "tiff";
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// QListWidget with drag & drop of files/folders from the OS file manager
// ---------------------------------------------------------------------------
class FileList : public QListWidget
{
    Q_OBJECT
public:
    explicit FileList(QWidget *parent = nullptr) : QListWidget(parent)
    {
        setAcceptDrops(true);
        setSelectionMode(QAbstractItemView::ExtendedSelection);
    }

signals:
    void urlsDropped(const QList<QUrl> &urls);

protected:
    void dragEnterEvent(QDragEnterEvent *event) override
    {
        if (event->mimeData()->hasUrls())
            event->acceptProposedAction();
    }
    void dragMoveEvent(QDragMoveEvent *event) override
    {
        if (event->mimeData()->hasUrls())
            event->acceptProposedAction();
    }
    void dropEvent(QDropEvent *event) override
    {
        if (event->mimeData()->hasUrls()) {
            emit urlsDropped(event->mimeData()->urls());
            event->acceptProposedAction();
        }
    }
};

// ---------------------------------------------------------------------------
// Main window
// ---------------------------------------------------------------------------
class ImgResizer : public QWidget
{
    Q_OBJECT
public:
    explicit ImgResizer(QWidget *parent = nullptr);

private slots:
    void addFilesClicked();
    void addFolderClicked();
    void removeSelectedClicked();
    void clearClicked();
    void onUrlsDropped(const QList<QUrl> &urls);
    void sameDirToggled(bool on);
    void formatChanged(int index);
    void modeChanged(int index);
    void updateQualityLabel(int value);
    void pickPadColor();
    void browseOutputDir();
    void openOutputDir();
    void browseBinary();
    void testBinary();
    void updatePreview();
    void startClicked();
    void cancelClicked();
    void procFinished(int exitCode, QProcess::ExitStatus status);
    void procError(QProcess::ProcessError error);
    void procStderrReady();

private:
    void addFile(const QString &path);
    void scanFolder(const QString &dir);
    void updateCounts();
    void appendLog(const QString &line, bool error = false);
    void setRunningUI(bool running);
    bool probeBinary(const QString &bin, QString *versionLine) const;
    QStringList buildConvertArgs(const QString &input, const QString &output) const;
    QString buildOutputPath(const QString &input) const;
    QString resizeGeometry() const;
    QString extentGeometry() const;
    bool validateForRun(QString *err) const;
    void processNext();
    void finishRun(bool cancelled);
    QString displayCommand(const QString &bin, const QStringList &args) const;

    // --- file list ---
    FileList     *fileList;
    QPushButton  *btnAdd, *btnAddFolder, *btnRemove, *btnClear;
    QLabel       *filesLabel;

    // --- resize options ---
    QComboBox    *modeBox;
    QLabel       *widthLabel, *heightLabel, *percentLabel, *presetLabel;
    QSpinBox     *widthSpin, *heightSpin, *percentSpin;
    QComboBox    *presetBox;
    QCheckBox    *noEnlargeChk;
    QLabel       *modeHint;

    // --- output options ---
    QCheckBox    *sameDirChk, *overwriteChk, *stripChk, *progressiveChk, *srgbChk;
    QLineEdit    *outDirEdit, *suffixEdit;
    QPushButton  *btnBrowseOut, *btnOpenOut;
    QComboBox    *formatBox;
    QSlider      *qualitySlider;
    QLabel       *qualityValue;

    // --- advanced options ---
    QComboBox    *filterBox;
    QCheckBox    *sharpenChk, *autoOrientChk;
    QPushButton  *btnPadColor;
    QLineEdit    *binaryEdit;
    QPushButton  *btnBrowseBin, *btnTestBin;
    QLabel       *versionLabel;

    // --- bottom ---
    QTextEdit      *previewEdit;
    QProgressBar   *progressBar;
    QLabel         *statusLabel;
    QPushButton    *btnStart, *btnCancel;
    QPlainTextEdit *logEdit;

    QColor          mPadColor;
    QString         mLastDir;
    QSet<QString>   mAdded;
    QList<QWidget*> mUiBlocks;

    QProcess    *mProc;
    QStringList  mQueue;
    int          mIndex, mDone, mFailed;
    bool         mRunning, mCancelRequested;
    QString      mCurrentBinary, mCurrentInput, mCurrentOutput, mErrBuffer;
};

// ---------------------------------------------------------------------------
ImgResizer::ImgResizer(QWidget *parent)
    : QWidget(parent),
      mPadColor(Qt::white), mLastDir(QDir::homePath()),
      mProc(nullptr), mIndex(0), mDone(0), mFailed(0),
      mRunning(false), mCancelRequested(false)
{
    setWindowTitle("Advanced Image Resizer - ImageMagick convert frontend");
    resize(1120, 780);

    // ================= top bar =================
    btnAdd       = new QPushButton("Add Files...");
    btnAddFolder = new QPushButton("Add Folder...");
    btnRemove    = new QPushButton("Remove Selected");
    btnClear     = new QPushButton("Clear List");
    filesLabel   = new QLabel("No files added yet");
    filesLabel->setStyleSheet("color:#666;");

    QHBoxLayout *topLayout = new QHBoxLayout;
    topLayout->addWidget(btnAdd);
    topLayout->addWidget(btnAddFolder);
    topLayout->addWidget(btnRemove);
    topLayout->addWidget(btnClear);
    topLayout->addStretch(1);
    topLayout->addWidget(filesLabel);
    QWidget *topBar = new QWidget;
    topBar->setLayout(topLayout);

    // ================= file list =================
    QGroupBox *filesBox = new QGroupBox("Images to process");
    QVBoxLayout *filesLayout = new QVBoxLayout(filesBox);
    filesLayout->setContentsMargins(6, 6, 6, 6);
    fileList = new FileList;
    QLabel *dropHint = new QLabel("Tip: drag && drop files or folders into the list.");
    dropHint->setStyleSheet("color:#888;");
    filesLayout->addWidget(fileList, 1);
    filesLayout->addWidget(dropHint);

    // ================= resize group =================
    QGroupBox *resizeBox = new QGroupBox("Resize");
    QFormLayout *resizeForm = new QFormLayout(resizeBox);

    modeBox = new QComboBox;
    modeBox->addItem("Scale by percentage");
    modeBox->addItem("Fit within box (keep aspect ratio)");
    modeBox->addItem("Exact size (may distort)");
    modeBox->addItem("Fill & center-crop");
    modeBox->addItem("Fit & pad (letterbox)");
    modeBox->addItem("Web preset (downscale long edge)");

    widthSpin = new QSpinBox;
    widthSpin->setRange(0, 30000);
    widthSpin->setValue(1920);
    widthSpin->setSuffix(" px");
    widthSpin->setSpecialValueText("auto");

    heightSpin = new QSpinBox;
    heightSpin->setRange(0, 30000);
    heightSpin->setValue(1080);
    heightSpin->setSuffix(" px");
    heightSpin->setSpecialValueText("auto");

    percentSpin = new QSpinBox;
    percentSpin->setRange(1, 1000);
    percentSpin->setValue(50);
    percentSpin->setSuffix(" %");

    presetBox = new QComboBox;
    for (int i = 0; i < kWebPresetCount; ++i)
        presetBox->addItem(kWebPresets[i].label);

    noEnlargeChk = new QCheckBox("Never enlarge (only downscale)");
    noEnlargeChk->setChecked(true);

    modeHint = new QLabel;
    modeHint->setWordWrap(true);
    modeHint->setStyleSheet("color:#666;");

    widthLabel   = new QLabel("Width:");
    heightLabel  = new QLabel("Height:");
    percentLabel = new QLabel("Scale:");
    presetLabel  = new QLabel("Preset:");

    resizeForm->addRow("Mode:", modeBox);
    resizeForm->addRow(widthLabel, widthSpin);
    resizeForm->addRow(heightLabel, heightSpin);
    resizeForm->addRow(percentLabel, percentSpin);
    resizeForm->addRow(presetLabel, presetBox);
    resizeForm->addRow(noEnlargeChk);
    resizeForm->addRow(modeHint);

    // ================= output group =================
    QGroupBox *outBox = new QGroupBox("Output");
    QFormLayout *outForm = new QFormLayout(outBox);

    sameDirChk = new QCheckBox("Save next to the originals");
    sameDirChk->setChecked(true);

    outDirEdit  = new QLineEdit(QDir::homePath());
    btnBrowseOut = new QPushButton("Browse...");
    btnOpenOut   = new QPushButton("Open");
    QHBoxLayout *dirRow = new QHBoxLayout;
    dirRow->addWidget(outDirEdit, 1);
    dirRow->addWidget(btnBrowseOut);
    dirRow->addWidget(btnOpenOut);

    suffixEdit = new QLineEdit;
    suffixEdit->setPlaceholderText("_resized");

    overwriteChk = new QCheckBox("Overwrite existing files");

    formatBox = new QComboBox;
    for (size_t i = 0; i < sizeof(kFormats) / sizeof(kFormats[0]); ++i)
        formatBox->addItem(kFormats[i].label);

    qualitySlider = new QSlider(Qt::Horizontal);
    qualitySlider->setRange(1, 100);
    qualitySlider->setValue(85);
    qualitySlider->setToolTip("JPEG / WebP / TIFF compression quality");
    qualityValue = new QLabel("85");

    QHBoxLayout *qualRow = new QHBoxLayout;
    qualRow->addWidget(qualitySlider, 1);
    qualRow->addWidget(qualityValue);

    stripChk = new QCheckBox("Strip metadata (EXIF, ICC profiles)");
    stripChk->setChecked(true);
    progressiveChk = new QCheckBox("Progressive JPEG (interlaced)");
    progressiveChk->setChecked(true);
    srgbChk = new QCheckBox("Convert to sRGB (recommended for web)");
    srgbChk->setChecked(true);

    outForm->addRow(sameDirChk);
    outForm->addRow("Folder:", dirRow);
    outForm->addRow("File suffix:", suffixEdit);
    outForm->addRow(overwriteChk);
    outForm->addRow("Format:", formatBox);
    outForm->addRow("Quality:", qualRow);
    outForm->addRow(stripChk);
    outForm->addRow(progressiveChk);
    outForm->addRow(srgbChk);

    // ================= advanced group (collapsible) =================
    QGroupBox *advBox = new QGroupBox("Advanced options");
    advBox->setCheckable(true);
    advBox->setChecked(false);

    QWidget *advContent = new QWidget;
    QFormLayout *advForm = new QFormLayout(advContent);
    advForm->setContentsMargins(0, 6, 0, 0);

    filterBox = new QComboBox;
    for (size_t i = 0; i < sizeof(kFilters) / sizeof(kFilters[0]); ++i)
        filterBox->addItem(kFilters[i]);
    filterBox->setCurrentIndex(1); // Lanczos

    sharpenChk = new QCheckBox("Light sharpen after resize (-unsharp 0x0.6)");
    autoOrientChk = new QCheckBox("Auto-orient using EXIF rotation");
    autoOrientChk->setChecked(true);

    btnPadColor = new QPushButton;
    btnPadColor->setFixedSize(64, 22);
    btnPadColor->setStyleSheet(
        QString("background-color:%1; border:1px solid #888;").arg(mPadColor.name()));
    btnPadColor->setToolTip("Background color used by 'Fit & pad' mode");

    binaryEdit = new QLineEdit("convert");
    btnBrowseBin = new QPushButton("Browse...");
    btnTestBin   = new QPushButton("Test");
    QHBoxLayout *binRow = new QHBoxLayout;
    binRow->addWidget(binaryEdit, 1);
    binRow->addWidget(btnBrowseBin);
    binRow->addWidget(btnTestBin);

    versionLabel = new QLabel;
    versionLabel->setWordWrap(true);
    versionLabel->setStyleSheet("color:#666;");

    advForm->addRow("Resample filter:", filterBox);
    advForm->addRow(sharpenChk);
    advForm->addRow(autoOrientChk);
    advForm->addRow("Pad background:", btnPadColor);
    advForm->addRow("ImageMagick binary:", binRow);
    advForm->addRow(versionLabel);

    QVBoxLayout *advOuter = new QVBoxLayout(advBox);
    advOuter->addWidget(advContent);
    connect(advBox, &QGroupBox::toggled, advContent, &QWidget::setVisible);

    // ================= options scroll area =================
    QScrollArea *optionsScroll = new QScrollArea;
    optionsScroll->setWidgetResizable(true);
    optionsScroll->setFrameShape(QFrame::NoFrame);
    QWidget *options = new QWidget;
    QVBoxLayout *optionsLayout = new QVBoxLayout(options);
    optionsLayout->setContentsMargins(0, 0, 0, 0);
    optionsLayout->addWidget(resizeBox);
    optionsLayout->addWidget(outBox);
    optionsLayout->addWidget(advBox);
    optionsLayout->addStretch(1);
    optionsScroll->setWidget(options);

    QSplitter *splitter = new QSplitter(Qt::Horizontal);
    splitter->addWidget(filesBox);
    splitter->addWidget(optionsScroll);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);

    // ================= command preview =================
    QGroupBox *cmdBox = new QGroupBox("Command preview");
    QVBoxLayout *cmdLayout = new QVBoxLayout(cmdBox);
    cmdLayout->setContentsMargins(6, 6, 6, 6);
    previewEdit = new QTextEdit;
    previewEdit->setReadOnly(true);
    previewEdit->setFixedHeight(64);
    QFont mono("Monospace");
    mono.setStyleHint(QFont::TypeWriter);
    previewEdit->setFont(mono);
    cmdLayout->addWidget(previewEdit);

    // ================= run bar =================
    progressBar = new QProgressBar;
    progressBar->setRange(0, 1);
    statusLabel = new QLabel("Idle.");
    btnStart  = new QPushButton("Start");
    btnCancel = new QPushButton("Cancel");
    btnCancel->setEnabled(false);
    QHBoxLayout *runLayout = new QHBoxLayout;
    runLayout->addWidget(progressBar, 1);
    runLayout->addWidget(statusLabel);
    runLayout->addWidget(btnStart);
    runLayout->addWidget(btnCancel);

    // ================= log =================
    QGroupBox *logBox = new QGroupBox("Log");
    QVBoxLayout *logLayout = new QVBoxLayout(logBox);
    logLayout->setContentsMargins(6, 6, 6, 6);
    logEdit = new QPlainTextEdit;
    logEdit->setReadOnly(true);
    logEdit->setFixedHeight(140);
    logEdit->setFont(mono);
    logLayout->addWidget(logEdit);

    // ================= main layout =================
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->addWidget(topBar);
    mainLayout->addWidget(splitter, 1);
    mainLayout->addWidget(cmdBox);
    mainLayout->addLayout(runLayout);
    mainLayout->addWidget(logBox);

    mUiBlocks << topBar << filesBox << resizeBox << outBox << advBox;

    // ================= process =================
    mProc = new QProcess(this);
    connect(mProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &ImgResizer::procFinished);
    connect(mProc, &QProcess::errorOccurred, this, &ImgResizer::procError);
    connect(mProc, &QProcess::readyReadStandardError, this, &ImgResizer::procStderrReady);
    connect(mProc, &QProcess::readyReadStandardOutput, this, [this]() {
        mProc->readAllStandardOutput(); // convert is mostly silent; discard
    });

    // ================= wiring =================
    connect(btnAdd,       &QPushButton::clicked, this, &ImgResizer::addFilesClicked);
    connect(btnAddFolder, &QPushButton::clicked, this, &ImgResizer::addFolderClicked);
    connect(btnRemove,    &QPushButton::clicked, this, &ImgResizer::removeSelectedClicked);
    connect(btnClear,     &QPushButton::clicked, this, &ImgResizer::clearClicked);
    connect(fileList,     &FileList::urlsDropped, this, &ImgResizer::onUrlsDropped);

    connect(modeBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ImgResizer::modeChanged);
    connect(widthSpin,  QOverload<int>::of(&QSpinBox::valueChanged), this, &ImgResizer::updatePreview);
    connect(heightSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, &ImgResizer::updatePreview);
    connect(percentSpin,QOverload<int>::of(&QSpinBox::valueChanged), this, &ImgResizer::updatePreview);
    connect(presetBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ImgResizer::updatePreview);
    connect(noEnlargeChk, &QCheckBox::toggled, this, &ImgResizer::updatePreview);

    connect(sameDirChk, &QCheckBox::toggled, this, &ImgResizer::sameDirToggled);
    connect(btnBrowseOut, &QPushButton::clicked, this, &ImgResizer::browseOutputDir);
    connect(btnOpenOut,   &QPushButton::clicked, this, &ImgResizer::openOutputDir);
    connect(outDirEdit, &QLineEdit::textChanged, this, &ImgResizer::updatePreview);
    connect(suffixEdit, &QLineEdit::textChanged, this, &ImgResizer::updatePreview);
    connect(formatBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ImgResizer::formatChanged);
    connect(qualitySlider, &QSlider::valueChanged, this, &ImgResizer::updateQualityLabel);
    connect(stripChk,       &QCheckBox::toggled, this, &ImgResizer::updatePreview);
    connect(progressiveChk, &QCheckBox::toggled, this, &ImgResizer::updatePreview);
    connect(srgbChk,        &QCheckBox::toggled, this, &ImgResizer::updatePreview);

    connect(filterBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ImgResizer::updatePreview);
    connect(sharpenChk,    &QCheckBox::toggled, this, &ImgResizer::updatePreview);
    connect(autoOrientChk, &QCheckBox::toggled, this, &ImgResizer::updatePreview);
    connect(btnPadColor,   &QPushButton::clicked, this, &ImgResizer::pickPadColor);
    connect(btnBrowseBin,  &QPushButton::clicked, this, &ImgResizer::browseBinary);
    connect(btnTestBin,    &QPushButton::clicked, this, &ImgResizer::testBinary);
    connect(binaryEdit,    &QLineEdit::textChanged, this, &ImgResizer::updatePreview);

    connect(btnStart,  &QPushButton::clicked, this, &ImgResizer::startClicked);
    connect(btnCancel, &QPushButton::clicked, this, &ImgResizer::cancelClicked);

    // ================= initial state =================
    modeBox->setCurrentIndex(ModeWebPreset);
    presetBox->setCurrentIndex(2); // Full HD 1920
    formatBox->setCurrentIndex(FMT_KEEP);
    modeChanged(ModeWebPreset);
    sameDirToggled(true);
    formatChanged(FMT_KEEP);
    updateQualityLabel(qualitySlider->value());

    // Try to find ImageMagick automatically.
    QString found, ver;
    const QStringList candidates = QStringList() << "convert" << "magick";
    for (const QString &c : candidates) {
        if (probeBinary(c, &ver)) { found = c; break; }
    }
    binaryEdit->setText(found.isEmpty() ? "convert" : found);
    if (found.isEmpty()) {
        versionLabel->setText("WARNING: ImageMagick was not found on PATH. "
                              "Install it or set the full path to convert/magick "
                              "in the Advanced options.");
    } else {
        versionLabel->setText(ver);
    }

    appendLog("Ready. Add images, choose options and press Start.");
    updatePreview();
}

// ---------------------------------------------------------------------------
// File list handling
// ---------------------------------------------------------------------------
void ImgResizer::addFile(const QString &path)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || !isImageFile(path))
        return;
    const QString key = fi.absoluteFilePath();
    if (mAdded.contains(key))
        return;
    mAdded.insert(key);

    QListWidgetItem *item = new QListWidgetItem(
        QString("%1  (%2)").arg(fi.fileName(), humanSize(fi.size())));
    item->setData(Qt::UserRole, key);
    item->setToolTip(key);
    fileList->addItem(item);
}

void ImgResizer::scanFolder(const QString &dir)
{
    QStringList filters;
    for (const QString &ext : imageExtensions())
        filters << ("*." + ext);
    QDirIterator it(dir, filters, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        addFile(it.next());
}

void ImgResizer::addFilesClicked()
{
    QStringList filters;
    QString imgGlob;
    for (const QString &ext : imageExtensions())
        imgGlob += " *." + ext;
    filters << ("All images (" + imgGlob.trimmed() + ")") << "All files (*)";

    const QStringList files =
        QFileDialog::getOpenFileNames(this, "Add images", mLastDir, filters.join(";;"));
    if (files.isEmpty())
        return;
    mLastDir = QFileInfo(files.first()).absolutePath();
    for (const QString &f : files)
        addFile(f);
    updateCounts();
    updatePreview();
}

void ImgResizer::addFolderClicked()
{
    const QString dir = QFileDialog::getExistingDirectory(this, "Add folder", mLastDir);
    if (dir.isEmpty())
        return;
    mLastDir = dir;
    scanFolder(dir);
    updateCounts();
    updatePreview();
}

void ImgResizer::removeSelectedClicked()
{
    const QList<QListWidgetItem *> sel = fileList->selectedItems();
    for (QListWidgetItem *item : sel) {
        mAdded.remove(item->data(Qt::UserRole).toString());
        delete item;
    }
    updateCounts();
    updatePreview();
}

void ImgResizer::clearClicked()
{
    fileList->clear();
    mAdded.clear();
    updateCounts();
    updatePreview();
}

void ImgResizer::onUrlsDropped(const QList<QUrl> &urls)
{
    for (const QUrl &url : urls) {
        const QString local = url.toLocalFile();
        if (local.isEmpty())
            continue;
        if (QFileInfo(local).isDir())
            scanFolder(local);
        else
            addFile(local);
    }
    updateCounts();
    updatePreview();
}

void ImgResizer::updateCounts()
{
    qint64 total = 0;
    const int n = fileList->count();
    for (int i = 0; i < n; ++i)
        total += QFileInfo(fileList->item(i)->data(Qt::UserRole).toString()).size();
    filesLabel->setText(n ? QString("%1 file(s) - %2").arg(n).arg(humanSize(total))
                          : QString("No files added yet"));
}

// ---------------------------------------------------------------------------
// Option slots
// ---------------------------------------------------------------------------
void ImgResizer::sameDirToggled(bool on)
{
    outDirEdit->setEnabled(!on);
    btnBrowseOut->setEnabled(!on);
    btnOpenOut->setEnabled(true);
    updatePreview();
}

void ImgResizer::formatChanged(int index)
{
    const bool qualityOk = !(index == FMT_PNG || index == FMT_BMP);
    qualitySlider->setEnabled(qualityOk);
    qualityValue->setEnabled(qualityOk);
    updatePreview();
}

void ImgResizer::modeChanged(int index)
{
    const bool dims = (index == ModeFit || index == ModeExact ||
                       index == ModeFillCrop || index == ModePad);
    widthLabel->setVisible(dims);   widthSpin->setVisible(dims);
    heightLabel->setVisible(dims);  heightSpin->setVisible(dims);
    percentLabel->setVisible(index == ModePercent);
    percentSpin->setVisible(index == ModePercent);
    presetLabel->setVisible(index == ModeWebPreset);
    presetBox->setVisible(index == ModeWebPreset);
    noEnlargeChk->setVisible(index == ModeFit || index == ModeWebPreset);
    btnPadColor->setEnabled(index == ModePad);
    if (index >= 0 && index < int(sizeof(kModeHints) / sizeof(kModeHints[0])))
        modeHint->setText(kModeHints[index]);
    updatePreview();
}

void ImgResizer::updateQualityLabel(int value)
{
    qualityValue->setText(QString::number(value));
    updatePreview();
}

void ImgResizer::pickPadColor()
{
    const QColor c = QColorDialog::getColor(mPadColor, this, "Pad background color");
    if (!c.isValid())
        return;
    mPadColor = c;
    btnPadColor->setStyleSheet(
        QString("background-color:%1; border:1px solid #888;").arg(mPadColor.name()));
    updatePreview();
}

void ImgResizer::browseOutputDir()
{
    const QString dir = QFileDialog::getExistingDirectory(
        this, "Output folder", outDirEdit->text());
    if (!dir.isEmpty())
        outDirEdit->setText(dir);
}

void ImgResizer::openOutputDir()
{
    QString dir;
    if (sameDirChk->isChecked()) {
        dir = (fileList->count() > 0)
            ? QFileInfo(fileList->item(0)->data(Qt::UserRole).toString()).absolutePath()
            : QDir::homePath();
    } else {
        dir = outDirEdit->text();
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void ImgResizer::browseBinary()
{
    const QString bin = QFileDialog::getOpenFileName(this, "ImageMagick binary", mLastDir);
    if (!bin.isEmpty())
        binaryEdit->setText(bin);
}

void ImgResizer::testBinary()
{
    const QString bin = binaryEdit->text().trimmed().isEmpty()
                      ? QString("convert") : binaryEdit->text().trimmed();
    QString ver;
    if (probeBinary(bin, &ver)) {
        versionLabel->setText(ver);
        QMessageBox::information(this, "ImageMagick", ver);
    } else {
        versionLabel->setText("Binary test FAILED for: " + bin);
        QMessageBox::warning(this, "ImageMagick",
            "Could not run \"" + bin + " -version\" or it is not ImageMagick.\n\n"
            "On Windows, prefer the full path to magick.exe or convert.exe from "
            "the ImageMagick installation folder (the system 'convert' tool is "
            "something else).");
    }
    updatePreview();
}

// ---------------------------------------------------------------------------
// Binary probing
// ---------------------------------------------------------------------------
bool ImgResizer::probeBinary(const QString &bin, QString *versionLine) const
{
    QProcess p;
    QStringList args;
    if (isMagickWrapper(bin))
        args << "convert";
    args << "-version";
    p.start(bin, args);
    if (!p.waitForStarted(2000))
        return false;
    if (!p.waitForFinished(3000)) {
        p.kill();
        p.waitForFinished(500);
        return false;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0)
        return false;
    const QString out = QString::fromLocal8Bit(p.readAllStandardOutput());
    if (!out.contains("ImageMagick", Qt::CaseInsensitive))
        return false; // e.g. Windows system convert.exe
    if (versionLine)
        *versionLine = out.section('\n', 0, 0).trimmed();
    return true;
}

// ---------------------------------------------------------------------------
// Command building
// ---------------------------------------------------------------------------
QString ImgResizer::resizeGeometry() const
{
    const int mode = modeBox->currentIndex();
    if (mode == ModePercent)
        return QString::number(percentSpin->value()) + "%";
    if (mode == ModeWebPreset) {
        const int idx = qBound(0, presetBox->currentIndex(), kWebPresetCount - 1);
        const int edge = kWebPresets[idx].edge;
        return QString("%1x%1").arg(edge) + (noEnlargeChk->isChecked() ? ">" : "");
    }
    const int w = widthSpin->value(), h = heightSpin->value();
    QString g;
    if (w > 0 && h > 0)      g = QString("%1x%2").arg(w).arg(h);
    else if (w > 0)          g = QString::number(w);
    else                     g = "x" + QString::number(h);
    switch (mode) {
    case ModeFit:      if (noEnlargeChk->isChecked()) g += ">"; break;
    case ModeExact:    g += "!"; break;
    case ModeFillCrop: g += "^"; break;
    default: break;
    }
    return g;
}

QString ImgResizer::extentGeometry() const
{
    return QString("%1x%2").arg(widthSpin->value()).arg(heightSpin->value());
}

QStringList ImgResizer::buildConvertArgs(const QString &input, const QString &output) const
{
    const QString bin = binaryEdit->text().trimmed().isEmpty()
                      ? QString("convert") : binaryEdit->text().trimmed();
    QStringList a;
    if (isMagickWrapper(bin))
        a << "convert";

    a << input;
    if (autoOrientChk->isChecked())
        a << "-auto-orient";
    if (srgbChk->isChecked())                 // before -strip so ICC is honored
        a << "-colorspace" << "sRGB";

    const int fIdx = filterBox->currentIndex();
    if (fIdx > 0)
        a << "-filter" << QLatin1String(kFilters[fIdx]);

    a << "-resize" << resizeGeometry();

    const int mode = modeBox->currentIndex();
    if (mode == ModeFillCrop) {
        a << "-gravity" << "Center" << "-extent" << extentGeometry();
    } else if (mode == ModePad) {
        a << "-background" << mPadColor.name()
          << "-gravity" << "Center" << "-extent" << extentGeometry();
    }

    if (stripChk->isChecked())
        a << "-strip";
    if (sharpenChk->isChecked())
        a << "-unsharp" << "0x0.6";

    const int fmt = formatBox->currentIndex();
    if (qualityAppliesTo(output, fmt))
        a << "-quality" << QString::number(qualitySlider->value());

    const QString ext = QFileInfo(output).suffix().toLower();
    if (progressiveChk->isChecked() && (ext == "jpg" || ext == "jpeg"))
        a << "-interlace" << "Plane";
    if (ext == "jpg" || ext == "jpeg" || ext == "webp" || ext == "bmp")
        a << "-depth" << "8";

    a << output;
    return a;
}

QString ImgResizer::buildOutputPath(const QString &input) const
{
    const QFileInfo fi(input);
    const int fmt = formatBox->currentIndex();
    QString ext = (fmt == FMT_KEEP) ? fi.suffix() : QLatin1String(kFormats[fmt].ext);
    if (ext.isEmpty())
        ext = "jpg";

    QString dir = sameDirChk->isChecked() ? fi.absolutePath()
                                          : outDirEdit->text().trimmed();
    if (dir.isEmpty())
        dir = QDir::homePath();

    QString path = QDir(dir).filePath(fi.completeBaseName() + suffixEdit->text()
                                      + "." + ext);

    // Never silently overwrite the input file itself.
    if (QFileInfo(path).absoluteFilePath().compare(fi.absoluteFilePath(),
                                                   Qt::CaseInsensitive) == 0) {
        path = uniqueFilePath(path);
    } else if (QFile::exists(path) && !overwriteChk->isChecked()) {
        path = uniqueFilePath(path);
    }
    return path;
}

QString ImgResizer::displayCommand(const QString &bin, const QStringList &args) const
{
    QString line = shellQuote(bin);
    for (const QString &a : args)
        line += " " + shellQuote(a);
    return line;
}

// ---------------------------------------------------------------------------
// Preview
// ---------------------------------------------------------------------------
void ImgResizer::updatePreview()
{
    QString input, output;
    if (fileList->count() > 0) {
        input  = fileList->item(0)->data(Qt::UserRole).toString();
        output = buildOutputPath(input);
    } else {
        input  = "/path/to/input.jpg";
        output = buildOutputPath(input);
    }
    const QString bin = binaryEdit->text().trimmed().isEmpty()
                      ? QString("convert") : binaryEdit->text().trimmed();

    QString text = displayCommand(bin, buildConvertArgs(input, output));
    if (fileList->count() > 1)
        text += QString("\n... and the same for %1 more file(s).")
                    .arg(fileList->count() - 1);
    previewEdit->setPlainText(text);
}

// ---------------------------------------------------------------------------
// Run control
// ---------------------------------------------------------------------------
bool ImgResizer::validateForRun(QString *err) const
{
    const int mode = modeBox->currentIndex();
    const int w = widthSpin->value(), h = heightSpin->value();
    switch (mode) {
    case ModeFit:
        if (w <= 0 && h <= 0) { *err = "Set a width or a height (or both)."; return false; }
        break;
    case ModeExact:
    case ModeFillCrop:
    case ModePad:
        if (w <= 0 || h <= 0) { *err = "This mode needs both width and height."; return false; }
        break;
    default:
        break;
    }
    if (!sameDirChk->isChecked() && outDirEdit->text().trimmed().isEmpty()) {
        *err = "Choose an output folder.";
        return false;
    }
    return true;
}

void ImgResizer::startClicked()
{
    if (mRunning)
        return;
    if (fileList->count() == 0) {
        QMessageBox::information(this, "No images",
                                 "Add some image files first (drag && drop works too).");
        return;
    }
    QString err;
    if (!validateForRun(&err)) {
        QMessageBox::warning(this, "Check settings", err);
        return;
    }

    mCurrentBinary = binaryEdit->text().trimmed().isEmpty()
                   ? QString("convert") : binaryEdit->text().trimmed();
    QString ver;
    if (!probeBinary(mCurrentBinary, &ver)) {
        QMessageBox::critical(this, "ImageMagick not found",
            "Could not run \"" + mCurrentBinary + " -version\" or it is not ImageMagick.\n\n"
            "Install ImageMagick (https://imagemagick.org) or set the full path "
            "to convert / magick under Advanced options.");
        return;
    }

    if (!sameDirChk->isChecked()) {
        QDir d;
        if (!d.mkpath(outDirEdit->text().trimmed())) {
            QMessageBox::critical(this, "Output folder",
                                  "Could not create the output folder.");
            return;
        }
    }

    mQueue.clear();
    for (int i = 0; i < fileList->count(); ++i)
        mQueue << fileList->item(i)->data(Qt::UserRole).toString();

    mIndex = 0;
    mDone = 0;
    mFailed = 0;
    mCancelRequested = false;
    mRunning = true;
    setRunningUI(true);
    progressBar->setRange(0, mQueue.size());
    progressBar->setValue(0);
    appendLog(QString("Starting %1 file(s) with %2").arg(mQueue.size()).arg(ver));
    processNext();
}

void ImgResizer::cancelClicked()
{
    if (!mRunning)
        return;
    mCancelRequested = true;
    statusLabel->setText("Cancelling...");
    if (mProc->state() != QProcess::NotRunning)
        mProc->kill();
    else
        finishRun(true);
}

void ImgResizer::processNext()
{
    if (mCancelRequested) {
        finishRun(true);
        return;
    }
    if (mIndex >= mQueue.size()) {
        finishRun(false);
        return;
    }
    mCurrentInput  = mQueue.at(mIndex);
    mCurrentOutput = buildOutputPath(mCurrentInput);
    mErrBuffer.clear();

    const QStringList args = buildConvertArgs(mCurrentInput, mCurrentOutput);
    appendLog("$ " + displayCommand(mCurrentBinary, args));
    statusLabel->setText(QString("Processing %1 / %2: %3")
        .arg(mIndex + 1).arg(mQueue.size())
        .arg(QFileInfo(mCurrentInput).fileName()));
    mProc->start(mCurrentBinary, args);
}

void ImgResizer::procFinished(int exitCode, QProcess::ExitStatus status)
{
    mErrBuffer += QString::fromLocal8Bit(mProc->readAllStandardError());

    if (mCancelRequested) {
        appendLog("Cancelled by user.", true);
        finishRun(true);
        return;
    }
    if (status == QProcess::NormalExit && exitCode == 0) {
        ++mDone;
        appendLog("  [ok] " + QDir::toNativeSeparators(mCurrentOutput));
    } else {
        ++mFailed;
        appendLog("  [FAIL] exit " + QString::number(exitCode) +
                  (mErrBuffer.trimmed().isEmpty()
                       ? QString()
                       : QString(" - ") + mErrBuffer.trimmed()), true);
    }
    progressBar->setValue(mIndex + 1);
    ++mIndex;
    processNext();
}

void ImgResizer::procError(QProcess::ProcessError error)
{
    if (error == QProcess::FailedToStart) {
        appendLog("Failed to start: " + mCurrentBinary, true);
        ++mFailed;
        finishRun(false);
    }
}

void ImgResizer::procStderrReady()
{
    mErrBuffer += QString::fromLocal8Bit(mProc->readAllStandardError());
    if (mErrBuffer.size() > 8000)
        mErrBuffer = mErrBuffer.left(8000);
}

void ImgResizer::finishRun(bool cancelled)
{
    if (!mRunning)
        return;
    mRunning = false;
    setRunningUI(false);
    progressBar->setValue(progressBar->maximum());

    const QString summary = QString("Finished: %1 succeeded, %2 failed%3.")
        .arg(mDone).arg(mFailed).arg(cancelled ? " (cancelled)" : "");
    statusLabel->setText(summary);
    appendLog(summary);
}

void ImgResizer::setRunningUI(bool running)
{
    for (QWidget *w : mUiBlocks)
        w->setEnabled(!running);
    btnStart->setEnabled(!running);
    btnCancel->setEnabled(running);
}

// ---------------------------------------------------------------------------
void ImgResizer::appendLog(const QString &line, bool error)
{
    const QString t = QDateTime::currentDateTime().toString("HH:mm:ss");
    const QString esc = line.toHtmlEscaped().replace("\n", "<br>");
    if (error)
        logEdit->appendHtml(QString("<span style=\"color:#c0392b;\">[%1] %2</span>").arg(t, esc));
    else
        logEdit->appendHtml(QString("[%1] %2").arg(t, esc));
}

// ---------------------------------------------------------------------------
int main(int argc, char **argv)
{
    QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QApplication app(argc, argv);
    QApplication::setApplicationName("Advanced Image Resizer");

    ImgResizer w;
    w.show();
    return app.exec();
}

#include "main.moc"
