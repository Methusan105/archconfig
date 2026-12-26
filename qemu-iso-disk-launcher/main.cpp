#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

namespace {

const char *kOvmfCode = "/usr/share/edk2/x64/OVMF_CODE.4m.fd";
const char *kOvmfVars = "/usr/share/edk2/x64/OVMF_VARS.4m.fd";
const char *kOvmfVarsTemp = "/tmp/qemu-iso-disk-launcher-OVMF_VARS.fd";
const int kSpicePort = 5930;

QString shq(const QString &value)
{
    QString out = "'";
    for (const QChar c : value) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    return out + "'";
}

QString runCapture(const QStringList &program)
{
    QProcess process;
    process.start(program.first(), program.mid(1));
    process.waitForFinished(4000);
    return QString::fromLocal8Bit(process.readAllStandardOutput());
}

QStringList listDisks()
{
    QStringList disks;
    const QString out = runCapture({"lsblk", "-dn", "-o", "PATH,SIZE,MODEL"});
    for (const QString &line : out.split('\n', Qt::SkipEmptyParts)) {
        const QString trimmed = line.simplified();
        const QString path = trimmed.section(' ', 0, 0);
        if (!path.startsWith("/dev/"))
            continue;
        const QString size = trimmed.section(' ', 1, 1);
        const QString model = trimmed.section(' ', 2).trimmed();
        QString label = path + "  (" + size;
        if (!model.isEmpty())
            label += " " + model;
        label += ")";
        disks << label;
    }
    return disks;
}

QString detectOs(const QString &disk)
{
    if (disk.isEmpty())
        return "Detected OS: No drive selected";
    const QString out = runCapture({"lsblk", "-ln", "-o", "FSTYPE,LABEL", disk});
    bool ntfs = false, ext = false, vfat = false;
    for (const QString &line : out.split('\n', Qt::SkipEmptyParts)) {
        const QString fs = line.section(' ', 0, 0);
        if (fs == "ntfs" || fs == "fuseblk")
            ntfs = true;
        if (fs == "ext4" || fs == "btrfs" || fs == "xfs")
            ext = true;
        if (fs == "vfat")
            vfat = true;
    }
    if (ntfs && ext)
        return "Detected OS: Dual Boot (Windows / Linux)";
    if (ntfs)
        return "Detected OS: Windows OS (NTFS/EFI)";
    if (ext)
        return "Detected OS: Linux Installation";
    if (vfat)
        return "Detected OS: EFI / FAT partition";
    return "Detected OS: Raw Partition / Unknown FS";
}

QString spiceClient(QString *kind)
{
    QString path = QStandardPaths::findExecutable("remote-viewer");
    if (!path.isEmpty()) {
        *kind = "remote-viewer";
        return path;
    }
    path = QStandardPaths::findExecutable("spicy");
    if (!path.isEmpty()) {
        *kind = "spicy";
        return path;
    }
    *kind = "spicy";
    return QString();
}

}  // namespace

class Launcher : public QWidget
{
public:
    Launcher()
    {
        setWindowTitle("QEMU ISO/Disk Launcher");
        resize(760, 780);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(18, 18, 18, 18);
        root->setSpacing(12);

        auto *title = new QLabel("<b>QEMU ISO &amp; Disk Launcher</b>");
        title->setStyleSheet("font-size: 17px; color: #f8fafc;");
        root->addWidget(title);
        auto *subtitle = new QLabel("Boot direct target disks or ISO images in a safe QEMU UEFI environment.");
        subtitle->setStyleSheet("color: #94a3b8;");
        subtitle->setWordWrap(true);
        root->addWidget(subtitle);

        // TARGET DISK & DETECTED OS
        auto *targetBox = new QGroupBox("TARGET DISK & DETECTED OS");
        auto *targetLayout = new QFormLayout(targetBox);
        diskCombo = new QComboBox();
        diskCombo->addItem("No drive selected");
        for (const QString &disk : listDisks())
            diskCombo->addItem(disk);
        targetLayout->addRow("Target drive:", diskCombo);
        osLabel = new QLabel("Detected OS: Scanning...");
        osLabel->setStyleSheet("color: #38bdf8; font-weight: bold;");
        targetLayout->addRow(osLabel);
        root->addWidget(targetBox);

        // BOOT SOURCE OPTION
        auto *sourceBox = new QGroupBox("BOOT SOURCE OPTION");
        auto *sourceLayout = new QFormLayout(sourceBox);
        bootCombo = new QComboBox();
        bootCombo->addItem("Boot from ISO Image");
        bootCombo->addItem("Boot from Detected OS / Target Disk");
        sourceLayout->addRow("Boot source:", bootCombo);
        auto *isoRow = new QHBoxLayout();
        isoEdit = new QLineEdit();
        isoEdit->setPlaceholderText("Select ISO path...");
        browseButton = new QPushButton("Browse...");
        isoRow->addWidget(isoEdit);
        isoRow->addWidget(browseButton);
        sourceLayout->addRow("ISO image:", isoRow);
        root->addWidget(sourceBox);

        // INTERFACE CONTROLLER
        auto *controllerBox = new QGroupBox("INTERFACE CONTROLLER");
        auto *controllerLayout = new QFormLayout(controllerBox);
        controllerCombo = new QComboBox();
        controllerCombo->addItem("NVMe — Windows 10/11 native support");
        controllerCombo->addItem("SATA/AHCI — Universal compatibility");
        controllerCombo->addItem("VirtIO — Fast performance (requires guest drivers)");
        controllerLayout->addRow("Guest controller:", controllerCombo);
        root->addWidget(controllerBox);

        auto *resourceBox = new QGroupBox("RESOURCES");
        auto *resourceLayout = new QFormLayout(resourceBox);
        coresSpin = new QSpinBox();
        coresSpin->setRange(1, 64);
        coresSpin->setValue(4);
        resourceLayout->addRow("CPU Cores:", coresSpin);
        memorySpin = new QSpinBox();
        memorySpin->setRange(1, 512);
        memorySpin->setValue(8);
        memorySpin->setSuffix(" GB");
        resourceLayout->addRow("Memory Allocated:", memorySpin);
        root->addWidget(resourceBox);

        // EXECUTION OPTIONS
        auto *optionsBox = new QGroupBox("EXECUTION OPTIONS");
        auto *optionsLayout = new QVBoxLayout(optionsBox);
        kvmCheck = new QCheckBox("Enable KVM hardware acceleration");
        kvmCheck->setChecked(true);
        snapshotCheck = new QCheckBox("Snapshot mode (protect target drive from physical writes)");
        snapshotCheck->setChecked(true);
        unmountCheck = new QCheckBox("Unmount active partitions prior to VM boot");
        unmountCheck->setChecked(true);
        clipboardCheck = new QCheckBox("Shared clipboard with the guest (SPICE)");
        clipboardCheck->setChecked(false);
        QString kind;
        const QString client = spiceClient(&kind);
        clipboardHint = new QLabel();
        clipboardHint->setWordWrap(true);
        if (client.isEmpty()) {
            clipboardCheck->setEnabled(false);
            clipboardHint->setText("Install the spice client first: sudo pacman -S spice-gtk. The guest also needs spice-vdagent (spice-guest-tools on Windows).");
        } else {
            clipboardHint->setText("Uses " + kind + " for the display instead of the built-in window; the guest needs spice-vdagent (spice-guest-tools on Windows).");
        }
        clipboardHint->setStyleSheet("color: #94a3b8; font-size: 12px;");
        optionsLayout->addWidget(kvmCheck);
        optionsLayout->addWidget(snapshotCheck);
        optionsLayout->addWidget(unmountCheck);
        optionsLayout->addWidget(clipboardCheck);
        optionsLayout->addWidget(clipboardHint);
        root->addWidget(optionsBox);

        logView = new QPlainTextEdit();
        logView->setReadOnly(true);
        logView->setPlaceholderText("Execution Log:");
        logView->setMinimumHeight(140);
        root->addWidget(logView);

        launchButton = new QPushButton("Launch QEMU Environment");
        launchButton->setObjectName("launchButton");
        root->addWidget(launchButton);

        setStyleSheet(R"(
            QWidget { background-color: #0f172a; color: #f8fafc; font-family: "Inter", "Segoe UI", system-ui, sans-serif; font-size: 13px; }
            QGroupBox { background-color: #1e293b; border: 1px solid #334155; border-radius: 10px; margin-top: 24px; padding-top: 16px; font-weight: 600; color: #94a3b8; }
            QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 12px; padding: 0 6px; background-color: #0f172a; border-radius: 4px; color: #38bdf8; }
            QLabel { background: transparent; color: #cbd5e1; }
            QLineEdit, QComboBox, QSpinBox { background-color: #0f172a; border: 1px solid #334155; border-radius: 6px; padding: 6px 10px; color: #f8fafc; selection-background-color: #38bdf8; }
            QLineEdit:focus, QComboBox:focus, QSpinBox:focus { border: 1px solid #38bdf8; }
            QPushButton { background-color: #334155; border: 1px solid #475569; border-radius: 6px; padding: 7px 14px; color: #f8fafc; font-weight: 500; }
            QPushButton:hover { background-color: #475569; border-color: #64748b; }
            QPushButton#launchButton { background-color: #38bdf8; color: #0f172a; font-weight: 700; font-size: 14px; border: none; padding: 10px 14px; }
            QPlainTextEdit { background-color: #0b1220; border: 1px solid #334155; border-radius: 6px; color: #cbd5e1; }
            QCheckBox { color: #cbd5e1; }
        )");

        connect(diskCombo, &QComboBox::currentIndexChanged, this, [this](int) { refreshOs(); });
        connect(bootCombo, &QComboBox::currentIndexChanged, this, [this](int) { updateBootUiState(); });
        connect(browseButton, &QPushButton::clicked, this, [this]() {
            const QString file = QFileDialog::getOpenFileName(this, "Select ISO Image", QDir::homePath(), "ISO Files (*.iso)");
            if (!file.isEmpty()) {
                isoEdit->setText(file);
                bootCombo->setCurrentIndex(0);
                updateBootUiState();
            }
        });
        connect(launchButton, &QPushButton::clicked, this, [this]() { launch(); });

        refreshOs();
        updateBootUiState();
    }

private:
    QString selectedDisk() const
    {
        const QString text = diskCombo->currentText();
        const QString path = text.section(' ', 0, 0);
        return path.startsWith("/dev/") ? path : QString();
    }

    void refreshOs()
    {
        osLabel->setText(detectOs(selectedDisk()));
    }

    void updateBootUiState()
    {
        const bool iso = bootCombo->currentIndex() == 0;
        isoEdit->setEnabled(iso);
        browseButton->setEnabled(iso);
    }

    void appendLog(const QString &line)
    {
        logView->appendPlainText(line);
    }

    void launch()
    {
        const QString disk = selectedDisk();
        const bool bootIso = bootCombo->currentIndex() == 0;
        const QString iso = isoEdit->text().trimmed();
        if (bootIso && (iso.isEmpty() || !QFile::exists(iso))) {
            QMessageBox::warning(this, "Selection Error", "Please select a valid ISO file.");
            return;
        }
        if (!bootIso && disk.isEmpty()) {
            QMessageBox::warning(this, "Selection Error", "Please select a target drive to boot from.");
            return;
        }
        if (!snapshotCheck->isChecked() && !disk.isEmpty()) {
            const auto answer = QMessageBox::warning(this, "Critical Risk",
                "Direct write access granted to live host disk without snapshot mode! Proceed?",
                QMessageBox::Yes | QMessageBox::No);
            if (answer != QMessageBox::Yes)
                return;
        }
        const bool clipboard = clipboardCheck->isChecked();
        QString clientKind;
        const QString client = clipboard ? spiceClient(&clientKind) : QString();
        if (clipboard && client.isEmpty()) {
            QMessageBox::warning(this, "Selection Error", "No SPICE client found. Install spice-gtk.");
            return;
        }

        QStringList args;
        if (kvmCheck->isChecked()) {
            args << "-enable-kvm" << "-cpu" << "host";
        } else {
            args << "-cpu" << "max";
        }
        args << "-smp" << QString::number(coresSpin->value());
        args << "-m" << QString::number(memorySpin->value()) + "G";
        args << "-drive" << QString("if=pflash,format=raw,readonly=on,file=%1").arg(kOvmfCode);
        args << "-drive" << QString("if=pflash,format=raw,file=%1").arg(kOvmfVarsTemp);

        if (!disk.isEmpty()) {
            QString drive = QString("file=%1,format=raw,if=none,id=disk0").arg(disk);
            if (snapshotCheck->isChecked())
                drive += ",snapshot=on";
            args << "-drive" << drive;
            switch (controllerCombo->currentIndex()) {
            case 0:
                args << "-device" << "nvme,drive=disk0,serial=deadbeef";
                break;
            case 1:
                args << "-device" << "ahci,id=ahci0"
                     << "-device" << "ide-hd,drive=disk0,bus=ahci0.0";
                break;
            default:
                args << "-device" << "virtio-blk-pci,drive=disk0";
                break;
            }
        }
        if (bootIso)
            args << "-drive" << QString("file=%1,media=cdrom,if=ide").arg(iso);
        args << "-boot" << (bootIso ? "order=d,menu=on" : "order=c,menu=on");

        if (clipboard) {
            args << "-spice" << QString("port=%1,disable-tickets=on").arg(kSpicePort)
                 << "-device" << "virtio-serial-pci"
                 << "-chardev" << "spicevmc,id=vdagent,name=vdagent"
                 << "-device" << "virtserialport,chardev=vdagent,name=com.redhat.spice.0"
                 << "-display" << "none";
        }

        QString script = "set -e\n";
        if (unmountCheck->isChecked() && !disk.isEmpty())
            script += QString("for p in $(lsblk -ln -o PATH %1 | tail -n +2); do umount \"$p\" 2>/dev/null || true; done\n").arg(shq(disk));
        script += QString("cp -f %1 %2\n").arg(shq(kOvmfVars), shq(kOvmfVarsTemp));
        const QByteArray display = qgetenv("DISPLAY");
        const QByteArray xauth = qgetenv("XAUTHORITY");
        const QByteArray wayland = qgetenv("WAYLAND_DISPLAY");
        const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
        if (!display.isEmpty())
            script += QString("export DISPLAY=%1\n").arg(shq(QString::fromLocal8Bit(display)));
        if (!xauth.isEmpty())
            script += QString("export XAUTHORITY=%1\n").arg(shq(QString::fromLocal8Bit(xauth)));
        if (!wayland.isEmpty())
            script += QString("export WAYLAND_DISPLAY=%1\n").arg(shq(QString::fromLocal8Bit(wayland)));
        if (!runtime.isEmpty())
            script += QString("export XDG_RUNTIME_DIR=%1\n").arg(shq(QString::fromLocal8Bit(runtime)));

        QStringList quoted;
        quoted << shq("qemu-system-x86_64");
        for (const QString &arg : args)
            quoted << shq(arg);
        script += "exec " + quoted.join(' ') + "\n";

        appendLog("Elevating permissions & launching QEMU...");
        if (clipboard) {
            QTimer::singleShot(1500, this, [client, clientKind]() {
                if (clientKind == "remote-viewer")
                    QProcess::startDetached(client, {"spice://127.0.0.1:" + QString::number(kSpicePort)});
                else
                    QProcess::startDetached(client, {"-h", "127.0.0.1", "-p", QString::number(kSpicePort)});
            });
        }

        auto *process = new QProcess(this);
        process->setProcessChannelMode(QProcess::MergedChannels);
        connect(process, &QProcess::readyRead, this, [this, process]() {
            appendLog(QString::fromLocal8Bit(process->readAll()));
        });
        connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this, process](int code, QProcess::ExitStatus) {
                    appendLog(QString("QEMU process exited (Code %1)").arg(code));
                    process->deleteLater();
                });
        process->start("pkexec", {"sh", "-c", script});
    }

    QComboBox *diskCombo = nullptr;
    QLabel *osLabel = nullptr;
    QComboBox *bootCombo = nullptr;
    QLineEdit *isoEdit = nullptr;
    QPushButton *browseButton = nullptr;
    QComboBox *controllerCombo = nullptr;
    QSpinBox *coresSpin = nullptr;
    QSpinBox *memorySpin = nullptr;
    QCheckBox *kvmCheck = nullptr;
    QCheckBox *snapshotCheck = nullptr;
    QCheckBox *unmountCheck = nullptr;
    QCheckBox *clipboardCheck = nullptr;
    QLabel *clipboardHint = nullptr;
    QPlainTextEdit *logView = nullptr;
    QPushButton *launchButton = nullptr;
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("qemu-iso-disk-launcher");
    Launcher window;
    window.show();
    return app.exec();
}
