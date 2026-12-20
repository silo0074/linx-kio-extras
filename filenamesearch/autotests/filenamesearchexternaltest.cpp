/*
    SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
    SPDX-FileCopyrightText: 2025 Archaeopteryx Lithographica
*/

#include <QProcess>
#include <QStandardPaths>
#include <QTest>
#include <QUrlQuery>

#include <KIO/ListJob>

#include <filesystem>

class FilenameSearchExternalTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:

    QUrl buildSearchQuery(QByteArray searchString, QByteArray searchOptions, QString path);
    QByteArrayList doSearchQuery(QUrl url, KIO::ListJob::ListFlags listFlags);
    bool externalSearchInstalled(const QString searchScript);

    void initTestCase();

    void stringMatch_data();
    void stringMatch();

    void phraseMatch_data();
    void phraseMatch();

    void regexMatch_data();
    void regexMatch();

    void wordListMatch_data();
    void wordListMatch();

    void filenameContent_data();
    void filenameContent();

    void folderTree_data();
    void folderTree();

    void folderTreeSymlinks_data();
    void folderTreeSymlinks();

    void hiddenFilesAndFolders_data();
    void hiddenFilesAndFolders();

    void optionMatchCase_data();
    void optionMatchCase();

    void optionMatchWord_data();
    void optionMatchWord();

    void optionMatchOr_data();
    void optionMatchOr();

    void cleanupTestCase();

private:
    QString m_workingFolder = "";
    QString m_programName = "";
};

namespace
{

void addColumns()
{
    QTest::addColumn<QByteArray>("searchOptions");
    QTest::addColumn<QByteArray>("searchString");
    QTest::addColumn<QByteArrayList>("expectedFiles");
};

auto addRow = [](const char *name, const QByteArray &searchOptions, const QByteArray &searchString, const QByteArrayList &expectedFiles) {
    QTest::addRow("%s", name) << searchOptions << searchString << expectedFiles;
};
}

QUrl FilenameSearchExternalTest::buildSearchQuery(QByteArray searchString, QByteArray searchOptions, QString path)
{
    //  Encode the testfile directory

    QUrl searchFrom;
    searchFrom.setPath(QString(QUrl::toPercentEncoding(QStringLiteral("file://") + path)), QUrl::StrictMode);

    //  Parse the search options, create a map and build the query
    //  Add a "src=external" option to all queries

    QUrlQuery queryOptions(searchOptions);
    QList<std::pair<QString, QString>> map = {{QStringLiteral("search"), QString(searchString)}};
    map.append({{QStringLiteral("src"), QStringLiteral("external")}});
    map.append({{QStringLiteral("url"), searchFrom.toString()}});
    map.append(queryOptions.queryItems());

    QUrlQuery urlQuery;
    urlQuery.setQueryItems(map);

    //  Build the search Url

    QUrl url;
    url.setScheme("filenamesearch");
    url.setQuery(urlQuery);

    return (url);
}

QByteArrayList FilenameSearchExternalTest::doSearchQuery(QUrl url, KIO::ListJob::ListFlags listFlags)
{
    QByteArrayList results;

    KIO::ListJob *listJob = KIO::listDir(url, KIO::HideProgressInfo, listFlags);

    connect(this, &QObject::destroyed, listJob, [listJob]() {
        listJob->kill();
    });

    //  ListJob with IncludeHidden will read the match for "."

    connect(listJob, &KIO::ListJob::entries, this, [&](KJob *, const KIO::UDSEntryList &list) {
        if (listJob->error()) {
            qWarning() << "Searching failed:" << listJob->errorText();
            return;
        }

        for (auto entry : list) {
            const QByteArray fileName = entry.stringValue(KIO::UDSEntry::UDS_NAME).toUtf8();
            if (fileName != QByteArrayLiteral(".")) {
                results += fileName;
            }
        }
    });

    listJob->exec();

    std::sort(results.begin(), results.end());
    return results;
}

bool FilenameSearchExternalTest::externalSearchInstalled(const QString searchScript)
{
    bool externalScript = false;
    qInfo() << searchScript;

    if (!searchScript.isEmpty()) {
        QProcess process;
        process.setProgram(searchScript);
        process.setArguments({QStringLiteral("--check")});

        process.start(QIODeviceBase::ReadWrite | QIODeviceBase::Unbuffered);
        if (process.waitForStarted(5000)) {
            process.closeWriteChannel();
            process.waitForFinished(5000);
            externalScript = (process.exitCode() == 0);
        } else {
            qWarning() << searchScript << "failed to start:" << process.errorString();
        }
    }

    return (externalScript);
}

void FilenameSearchExternalTest::initTestCase()
{
    m_programName = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("kio_filenamesearch/kio-filenamesearch-grep"));
    if (!externalSearchInstalled(m_programName)) {
        QSKIP("External script not found");
        return;
    }

    //  Find the source folder for the test data, set up a destination folder
    //  that will contain the symlinked folders.

    const QString sourcePath = QFINDTESTDATA("data/folderTree");
    QString destinationPath = sourcePath;
    destinationPath.replace("/folderTree", "/folderTreeSymlinks");

    if (sourcePath.indexOf(QStringLiteral("filenamesearch/autotests/data")) < 0) {
        qInfo() << "Cannot find location of \"data/folderTree\"";
        m_workingFolder = "";
        return;
    } else {
        QDir destination(destinationPath);
        if (destination.removeRecursively()) {
            m_workingFolder = "";
        }
    }

    //  Programatically add a .bak file to the test data, a static file fails an audit
    //  when being uploaded to invent.
    //  Similarly the symlinks have to be created programatically to avoid trouble uploading.

    QFile::remove(sourcePath + QStringLiteral("/alice1.txt.bak"));

    if (!QFile::copy(sourcePath + QStringLiteral("/alice1.txt"), sourcePath + QStringLiteral("/alice1.txt.bak"))) {
        qInfo() << "Failed copying testfile alice1.txt to alice1.txt.bak";
    }

    //  Use std::filesystem::copy to copy folderTree as there's not a Qt equivalent.

    std::error_code result;
    std::filesystem::path sourceStdPath(sourcePath.toStdString());
    std::filesystem::path destinationStdPath(destinationPath.toStdString());

    std::filesystem::copy(sourceStdPath, destinationStdPath, std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_symlinks, result);

    if (result.value() != 0) {
        qWarning() << "Copy failed" << result.message();
        m_workingFolder = "";
    } else {
        m_workingFolder = destinationPath;
        const QString childParentLink = destinationPath + QStringLiteral("/child/parent");
        const QString grandchildParentLink = destinationPath + QStringLiteral("/child/grandchild/parent");
        const QString grandchildGrandparentLink = destinationPath + QStringLiteral("/child/grandchild/grandparent");
        QFile::link(QStringLiteral("../"), childParentLink);
        QFile::link(QStringLiteral("../"), grandchildParentLink);
        QFile::link(QStringLiteral("../../"), grandchildGrandparentLink);

        const QString hiddenChildParentLink = destinationPath + QStringLiteral("/.child/parent");
        QFile::link(QStringLiteral("../"), hiddenChildParentLink);
    }
};

void FilenameSearchExternalTest::cleanupTestCase()
{
    const QString sourcePath = QFINDTESTDATA("data/folderTree");
    if (sourcePath.indexOf(QStringLiteral("filenamesearch/autotests/data")) > 0) {
        QFile::remove(sourcePath + QStringLiteral("/alice1.txt.bak"));
    }

    if (m_workingFolder.indexOf(QStringLiteral("filenamesearch/autotests/data")) >= 0) {
        QDir dir(m_workingFolder);
        if (!dir.removeRecursively()) {
            qWarning() << "Failed to clean:" << m_workingFolder;
        }
    }
};

//  Tests of the external script (assuming ripgrep) explicitly state "syntax=regex"

void FilenameSearchExternalTest::stringMatch_data()
{
    addColumns();

    addRow("No Filename Match", QByteArray(""), QByteArrayLiteral("Cheshire"), {});
    addRow("Filename Match", QByteArray(""), QByteArrayLiteral("alice.txt"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Word Match", QByteArray(""), QByteArrayLiteral("alice"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Extension Match",
           QByteArray(""),
           QByteArrayLiteral(".txt"),
           {QByteArrayLiteral("Rabbit.TXT"), QByteArrayLiteral("alice.txt"), QByteArrayLiteral("rabbit.txt"), QByteArrayLiteral("walrus.txt")});
    addRow("Filename Leading Substring Match", QByteArray(""), QByteArrayLiteral("alic"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Trailing Substring Match", QByteArray(""), QByteArrayLiteral("lice.txt"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Substring Match", QByteArray(""), QByteArrayLiteral("lic"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Case Insensitive Match", QByteArray(""), QByteArrayLiteral("rabbit"), {QByteArrayLiteral("Rabbit.TXT"), QByteArrayLiteral("rabbit.txt")});

    addRow("No Content Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("Cheshire"), {});
    addRow("Content Word Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("Wonderland"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Leading Substring Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("Wonder"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Trailing Substring Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("land"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Substring Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("derl"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Case Insensitive Match",
           QByteArray("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("white"),
           {QByteArrayLiteral("Rabbit.TXT"), QByteArrayLiteral("rabbit.txt")});

    addRow("Content Word Apostrophe Match", QByteArray("syntax=regex&checkContent=yes"), QByteArrayLiteral("Alice's"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Word Escaped Apostrophe Match", QByteArray("checkContent=yes"), QByteArrayLiteral("Alice\'s"), {QByteArrayLiteral("alice.txt")});
}

void FilenameSearchExternalTest::stringMatch()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::phraseMatch_data()
{
    addColumns();

    addRow("No Content Phrase Match", QByteArray("syntax=phrase&checkContent=yes"), QByteArrayLiteral("Cheshire Cat"), {});
    addRow("Content Exact Phrase Match",
           QByteArray("syntax=phrase&checkContent=yes"),
           QByteArrayLiteral("Adventures in Wonderland"),
           {QByteArrayLiteral("alice.txt")});

    //  Check explicit phrase syntax searches

    addRow("Filename Phrase Query with Phrase Match", QByteArray("syntax=phrase"), QByteArrayLiteral("alice"), {QByteArrayLiteral("alice.txt")});
    addRow("Filename Phrase Query with Regex Match", QByteArray("syntax=phrase"), QByteArrayLiteral("al.*ce"), {});
    addRow("Content Phrase Query with Phrase Match",
           QByteArray("syntax=phrase&checkContent=yes"),
           QByteArrayLiteral("Adventures in Wonderland"),
           {QByteArrayLiteral("alice.txt")});
    addRow("No Content Phrase Query with Regex Match", QByteArray("syntax=phrase&checkContent=yes"), QByteArrayLiteral("Advent.* in Wond.*"), {});
}

void FilenameSearchExternalTest::phraseMatch()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");

    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::regexMatch_data()
{
    addColumns();

    addRow("Filename Regex Query with Regex Match", QByteArray("syntax=regex"), QByteArrayLiteral("al.*ce"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Regex Query with Regex Match",
           QByteArray("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("Advent.* in Wond.*"),
           {QByteArrayLiteral("alice.txt")});

    addRow("Content Start of String Match",
           QByteArrayLiteral("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("^Walrus"),
           {QByteArrayLiteral("walrus.txt")});
    addRow("No Content Start of String Match", QByteArrayLiteral("syntax=regex&checkContent=yes"), QByteArrayLiteral("^Carpenter"), {});
    addRow("Content End of String Match",
           QByteArrayLiteral("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("Carpenter$"),
           {QByteArrayLiteral("walrus.txt")});
    addRow("No Content End of String Match", QByteArrayLiteral("syntax=regex&checkContent=yes"), QByteArrayLiteral("Walrus$"), {});

    addRow("Content Word Escaped Backslash Match",
           QByteArray("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("Alice\\'s"),
           {QByteArrayLiteral("alice.txt")});

    addRow("Content Invalid Regular Expression", QByteArrayLiteral("syntax=regex&checkContent=yes"), QByteArrayLiteral("+"), {});
    addRow("Content Escaped Regex Special Character",
           QByteArrayLiteral("syntax=regex&checkContent=yes"),
           QByteArrayLiteral("\\+"),
           {QByteArrayLiteral("walrus.txt")});
    addRow("No Content Escaped Regex Special Character", QByteArrayLiteral("syntax=regex&checkContent=yes"), QByteArrayLiteral("\\*"), {});
}

void FilenameSearchExternalTest::regexMatch()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::wordListMatch_data()
{
    addColumns();

    //  Check searches for collections of words work rather than exact phrases.

    addRow("Content Soup Match", QByteArray("syntax=wordList&checkContent=yes"), QByteArrayLiteral("Adventures Wonderland"), {QByteArrayLiteral("alice.txt")});
    addRow("Content Random Soup Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("Wonderland Adventures"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Quoted Phrase Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("'Adventures in Wonderland'"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Underscore Separated Phrase Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("Adventures_in_Wonderland"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Quoted Multiline Phrase Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("'Wonderland Lewis'"),
           {QByteArrayLiteral("alice.txt")});
    addRow("No Content Single Quoted Phrase Match", QByteArray("syntax=wordList&checkContent=yes"), QByteArrayLiteral("'Wonderland Adventures'"), {});
    addRow("No Content Double Quoted Phrase Match", QByteArray("syntax=wordList&checkContent=yes"), QByteArrayLiteral("\"Wonderland Adventures\""), {});
    addRow("No Content Underscore Separated Phrase Match", QByteArray("syntax=wordList&checkContent=yes"), QByteArrayLiteral("Wonderland_Adventures"), {});
    addRow("Content Quoted Phrases Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("\"Adventures in Wonderland\" 'Lewis Carroll'"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Single Quoted Apostrophe Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("'Alice's Adventures'"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Double Quoted Apostrophe Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("\"Alice's Adventures\""),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Underscore Separated Apostrophe Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("Alice's_Adventures"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Single Quoted Escaped Apostrophe Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("'Alice\\'s Adventures'"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Double Quoted Escaped Apostrophe Match",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("\"Alice\\'s Adventures\""),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content three words pipeline",
           QByteArray("syntax=wordList&checkContent=yes"),
           QByteArrayLiteral("Adventures in Wonderland"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Regex Special Character", QByteArrayLiteral("syntax=wordList&checkContent=yes"), QByteArrayLiteral("+"), {QByteArrayLiteral("walrus.txt")});
    addRow("No Content Escaped Regex Special Character", QByteArrayLiteral("syntax=wordList&checkContent=yes"), QByteArrayLiteral("\\*"), {});
    addRow("No Content Quoted Regex Special Character", QByteArrayLiteral("syntax=wordList&checkContent=yes"), QByteArrayLiteral("'*'"), {});
}

void FilenameSearchExternalTest::wordListMatch()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");

    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::filenameContent_data()
{
    addColumns();

    addRow("Filename Match", QByteArrayLiteral(""), QByteArrayLiteral("alice1"), {QByteArrayLiteral("alice1.txt")});

    addRow("Filename Match Word Negation", QByteArrayLiteral(""), QByteArrayLiteral("alice -alice2 -alice3"), {QByteArrayLiteral("alice1.txt")});

    // Negated folder contains a space so it must be replaced with an underscore by the user.
    addRow("Filename Match Folder Negation",
           QByteArrayLiteral(""),
           QByteArrayLiteral("alice -/negated_folder"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice2.txt")});

    addRow("Filename Match Underscore",
           QByteArrayLiteral(""),
           QByteArrayLiteral("my_tutorial"),
           {QByteArrayLiteral("my tutorial.txt"), QByteArrayLiteral("my_tutorial.txt")});

    addRow("No Content Match", QByteArrayLiteral("syntax=regex&checkContent=yes"), QByteArrayLiteral("wonderland"), {});

    addRow("Content Match", QByteArrayLiteral("checkContent=yes"), QByteArrayLiteral("curiouser"), {QByteArrayLiteral("alice2.txt")});

    addRow("Filename and Content Match",
           QByteArrayLiteral("checkContent=yes"),
           QByteArrayLiteral("alice"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice2.txt"), QByteArrayLiteral("alice3.txt")});
}

void FilenameSearchExternalTest::filenameContent()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/filename-content");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

//  Search including hidden files, to catch the .bak (that may be considered hidden)

//  A filename search for "alice" finds the .bak, backup file,
//  The external search script (assuming ripgrep) searches .bak files, whereas the simple search does not (they are not text/plain).

void FilenameSearchExternalTest::folderTree_data()
{
    addColumns();

    addRow("Filename Match",
           QByteArray(""),
           QByteArrayLiteral("alice"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice1.txt.bak"), QByteArrayLiteral("alice2.txt"), QByteArrayLiteral("alice3.txt")});

    addRow("Content Match",
           QByteArray("checkContent=yes"),
           QByteArrayLiteral("wonderland"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice2.txt"), QByteArrayLiteral("alice3.txt")});
}

void FilenameSearchExternalTest::folderTree()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/folderTree");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {KIO::ListJob::ListFlag::IncludeHidden});

    QCOMPARE(results, expectedFiles);
}

//  A filename search for "alice" finds the .bak, backup file,
//  however a content search does not consider .bak text/plain.

void FilenameSearchExternalTest::folderTreeSymlinks_data()
{
    addColumns();

    addRow("Filename Match",
           QByteArray(""),
           QByteArrayLiteral("alice"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice1.txt.bak"), QByteArrayLiteral("alice2.txt"), QByteArrayLiteral("alice3.txt")});

    addRow("Content Match",
           QByteArray("checkContent=yes"),
           QByteArrayLiteral("wonderland"),
           {QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice2.txt"), QByteArrayLiteral("alice3.txt")});
}

void FilenameSearchExternalTest::folderTreeSymlinks()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/folderTreeSymlinks/child");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QEXPECT_FAIL("Filename Match", "Should handle symlinked duplicates", Continue);
    QEXPECT_FAIL("Content Match", "Should handle symlinked duplicates", Continue);
    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::hiddenFilesAndFolders_data()
{
    addColumns();

    addRow("Content Match - Hidden Files and Folders",
           QByteArray("syntax=regex&includeHidden=yes&checkContent=yes"),
           QByteArrayLiteral("Wonderland"),
           {QByteArrayLiteral(".alice2.txt"), QByteArrayLiteral(".alice4.txt"), QByteArrayLiteral("alice1.txt"), QByteArrayLiteral("alice3.txt")});
    addRow("File Match - Exclude Hidden Files and Folders",
           QByteArray("syntax=wordList&includeHidden=no"),
           QByteArrayLiteral("alice"),
           {QByteArrayLiteral("alice1.txt")});
}

void FilenameSearchExternalTest::hiddenFilesAndFolders()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/hiddenFilesAndFolders");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), KIO::ListJob::ListFlag::IncludeHidden);

    QCOMPARE(results, expectedFiles);
}

// --- MatchCase Test ---
void FilenameSearchExternalTest::optionMatchCase_data()
{
    addColumns(); // searchOptions, searchString, expectedFiles

    // Filename tests
    addRow("Case Insensitive (Default)",
           QByteArrayLiteral("matchCase=0"),
           QByteArrayLiteral("RABBIT"),
           {QByteArrayLiteral("Rabbit.TXT"), QByteArrayLiteral("rabbit.txt")});
    addRow("Case Sensitive Match", QByteArrayLiteral("matchCase=1"), QByteArrayLiteral("Rabbit"), {QByteArrayLiteral("Rabbit.TXT")});
    addRow("Case Sensitive Miss", QByteArrayLiteral("matchCase=1"), QByteArrayLiteral("RABBIT"), {});

    // Content tests
    addRow("Content Case Sensitive Match",
           QByteArrayLiteral("checkContent=yes&matchCase=1"),
           QByteArrayLiteral("Wonderland"),
           {QByteArrayLiteral("alice.txt")});
    addRow("Content Case Sensitive Miss", QByteArrayLiteral("checkContent=yes&matchCase=1"), QByteArrayLiteral("WONDERLAND"), {});
}

void FilenameSearchExternalTest::optionMatchCase()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});
    QCOMPARE(results, expectedFiles);
}

void FilenameSearchExternalTest::optionMatchWord_data()
{
    addColumns();

    // Filename tests
    // Partial substring match vs Exact word match
    addRow("Match Substring (Default)", QByteArrayLiteral("matchWord=0"), QByteArrayLiteral("ali"), {QByteArrayLiteral("alice.txt")});
    addRow("Match Word Miss (Substring Only)", QByteArrayLiteral("matchWord=1"), QByteArrayLiteral("ali"), {});
    addRow("Match Word Hit (Full Word)", QByteArrayLiteral("matchWord=1"), QByteArrayLiteral("alice"), {QByteArrayLiteral("alice.txt")});

    // Content tests
    addRow("Content Match Word Substring Miss", QByteArrayLiteral("checkContent=yes&matchWord=1"), QByteArrayLiteral("Wonder"), {});
    addRow("Content Match Word Full Word Hit",
           QByteArrayLiteral("checkContent=yes&matchWord=1"),
           QByteArrayLiteral("Wonderland"),
           {QByteArrayLiteral("alice.txt")});
}

void FilenameSearchExternalTest::optionMatchWord()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});

    QCOMPARE(results, expectedFiles);
}

// --- MatchOr Test ---
void FilenameSearchExternalTest::optionMatchOr_data()
{
    addColumns();

    // Filename tests
    addRow("AND Mode (Default) - Requires Both", QByteArrayLiteral("matchMode=and"), QByteArrayLiteral("alice rabbit"), {});
    // Syntax wordlist must be specified since if not it will fall-back to regex which won't work with OR mode.
    addRow("OR Mode - Matches Either",
           QByteArrayLiteral("syntax=wordList&matchMode=or"),
           QByteArrayLiteral("alice rabbit"),
           {QByteArrayLiteral("Rabbit.TXT"), QByteArrayLiteral("alice.txt"), QByteArrayLiteral("rabbit.txt")});

    // Content & Cross (Filename + Content) tests
    addRow("Content OR Mode - Matches Either Content Word",
           QByteArrayLiteral("syntax=wordList&checkContent=yes&matchMode=or"),
           QByteArrayLiteral("Cheshire Walrus"),
           {QByteArrayLiteral("walrus.txt")});
    addRow("Cross OR Mode - Matches Filename OR Content",
           QByteArrayLiteral("syntax=wordList&checkContent=yes&matchMode=or"),
           QByteArrayLiteral("alice Walrus"),
           {QByteArrayLiteral("alice.txt"), QByteArrayLiteral("walrus.txt")});
}

void FilenameSearchExternalTest::optionMatchOr()
{
    QFETCH(QByteArray, searchOptions);
    QFETCH(QByteArray, searchString);
    QFETCH(QByteArrayList, expectedFiles);

    const QString path = QFINDTESTDATA("data/stringMatch");
    QByteArrayList results = doSearchQuery(buildSearchQuery(searchString, searchOptions, path), {});
    QCOMPARE(results, expectedFiles);
}

QTEST_MAIN(FilenameSearchExternalTest)

#include "filenamesearchexternaltest.moc"
