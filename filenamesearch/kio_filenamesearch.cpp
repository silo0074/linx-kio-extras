/*
 *   SPDX-FileCopyrightText: 2010 Peter Penz <peter.penz19@gmail.com>
 *   SPDX-FileCopyrightText: 2023 Harald Sitter <sitter@kde.org>
 *
 *   SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "kio_filenamesearch.h"
#include "udsentry_compat.h"

#include "kio_filenamesearch_debug.h"

#include <KFileItem>
#include <KIO/FileCopyJob>
#include <KIO/ListJob>
#include <KLocalizedString>

#include <QCoreApplication>
#include <QDBusInterface>
#include <QDir>
#include <QMimeDatabase>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUrl>
#include <QUrlQuery>

namespace
{

QString ensureTrailingSlash(const QString &str)
{
    QString path = str;
    if (!path.endsWith(QLatin1Char('/'))) {
        path += QLatin1Char('/');
    }
    return path;
}

bool hasBeenVisited(const QString &path, std::set<QString> &seenDirs)
{
    // If the file or folder is within any of the seenDirs, it has already
    // been visited, skip the entry.

    for (auto iterator : seenDirs) {
        if (path.startsWith(iterator)) {
            return true;
        }
    }
    return false;
}

bool isSameOrInside(const QString &path, const QString &dir)
{
    return path == dir || path.startsWith(ensureTrailingSlash(dir));
}

bool isInside(const QString &path, const QString &dir)
{
    return path != dir && path.startsWith(ensureTrailingSlash(dir));
}

//  Returns a regex with special characters escaped while still allowing flexible
//  matches of whitespace.

QString escapePhrase(const QString &regex)
{
    static const QString sepPlaceholder = QStringLiteral("@@KIOSEP@@");
    QString normalized = regex;

    // [\\s_]+ means "one or more whitespace characters (\s) or underscores (_)".
    // Replacing that with @@KIOSEP@@ temporarily hides spaces/underscores behind harmless letters and @ signs.
    normalized.replace(QRegularExpression(QStringLiteral("[\\s_]+")), sepPlaceholder);

    QString escaped = QRegularExpression::escape(normalized);
    // Replace escaped placeholder with a character class matching whitespace or underscore
    escaped.replace(QRegularExpression::escape(sepPlaceholder), QStringLiteral("[\\s_]+"));

    return escaped;
}

QString escapeAwkRegex(const QString &pattern)
{
    QString working = pattern;
    static const QString awkSepPlaceholder = QStringLiteral("@@AWKSEP@@");

    working.replace(QRegularExpression(QStringLiteral("[\\s_]+")), awkSepPlaceholder);

    // Escape standard awk/egrep regex special characters.
    // Note: We avoid escaping single quotes (') so the shell wrapper can safely handle apostrophes.
    static const QString specialChars = QStringLiteral(R"(\.[]{}()*+?^$|/)");
    for (int i = 0; i < specialChars.length(); ++i) {
        working.replace(specialChars.at(i), QStringLiteral("\\") + specialChars.at(i));
    }

    working.replace(awkSepPlaceholder, QStringLiteral("[[:space:]_]+"));

    return working;
}
}

namespace FileNameSearch
{
using namespace FileNameSearch;

// Pseudo plugin class to embed meta data
class KIOPluginForMetaData : public QObject
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.kde.kio.worker.filenamesearch" FILE "filenamesearch.json")
};

FileNameSearchProtocol::FileNameSearchProtocol(const QByteArray &pool, const QByteArray &app)
    : QObject()
    , WorkerBase("search", pool, app)
{
    QDBusInterface kded(QStringLiteral("org.kde.kded6"), QStringLiteral("/kded"), QStringLiteral("org.kde.kded6"));
    kded.call(QStringLiteral("loadModule"), QStringLiteral("filenamesearchmodule"));
}

FileNameSearchProtocol::~FileNameSearchProtocol() = default;

KIO::WorkerResult FileNameSearchProtocol::stat(const QUrl &url)
{
    if (!(url.path().isEmpty() || url.path() == QStringLiteral("/"))) {
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_STAT, url.toString());
    }

    KIO::UDSEntry uds;
    KIOExtras::insertStrings(uds,
                             {
                                 {KIO::UDSEntry::UDS_MIME_TYPE, QStringLiteral("inode/directory")},
                                 {KIO::UDSEntry::UDS_ICON_OVERLAY_NAMES, QStringLiteral("baloo")},
                                 {KIO::UDSEntry::UDS_DISPLAY_TYPE, i18n("Search Folder")},
                                 {KIO::UDSEntry::UDS_URL, url.url()},
                             });

    QUrlQuery query(url);
    QString title = query.queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded);
    if (!title.isEmpty()) {
        KIOExtras::insertStrings(uds,
                                 {
                                     {KIO::UDSEntry::UDS_NAME, title},
                                     {KIO::UDSEntry::UDS_DISPLAY_NAME, title},
                                 });
    }

    KIOExtras::insertNumbers(uds,
                             {
                                 {KIO::UDSEntry::UDS_ACCESS, 0700},
                                 {KIO::UDSEntry::UDS_FILE_TYPE, S_IFDIR},
                             });

    statEntry(uds);
    return KIO::WorkerResult::pass();
}

// Create a UDSEntry for "."
void FileNameSearchProtocol::listRootEntry()
{
    KIO::UDSEntry entry;
    entry.fastInsert(KIO::UDSEntry::UDS_NAME, QStringLiteral("."));
    KIOExtras::insertNumbers(entry,
                             {
                                 {KIO::UDSEntry::UDS_FILE_TYPE, S_IFDIR},
                                 {KIO::UDSEntry::UDS_SIZE, 0},
                                 {KIO::UDSEntry::UDS_ACCESS, S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP | S_IROTH | S_IXOTH},
                             });
    listEntry(entry);
}

FileNameSearchProtocol::SearchOptions
FileNameSearchProtocol::parseSearchOptions(const QString optionContent, const QString optionHidden, const SearchOption defaultOptions)
{
    //  If SearchOption::SearchFileName
    //     Match the search query in the filename
    //  If SearchOption::SearchContent
    //     Match the search query in the filename and the content (of text/plain files)
    //  If SearchOption::IncludeHidden
    //     Search hidden files and within hidden folders
    //  If SearchOption::IncludeHiddenFiles
    //     Search hidden files (but don't navigate down into hidden folders)
    //  If SearchOption::IncludeHiddenFolders
    //     Recurively search hidden folders (without reading hidden files)

    SearchOptions options(defaultOptions);

    if (QString::compare(optionContent, QLatin1String("no"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::SearchFileName);
    } else if (QString::compare(optionContent, QLatin1String("yes"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::SearchContent);
    }

    if (QString::compare(optionHidden, QLatin1String("yes"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::IncludeHidden);
    } else if (QString::compare(optionHidden, QLatin1String("filesandfolders"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::IncludeHidden);
    } else if (QString::compare(optionHidden, QLatin1String("folders"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::IncludeHiddenFolders);
    } else if (QString::compare(optionHidden, QLatin1String("files"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::IncludeHiddenFiles);
    }
    return options;
}

FileNameSearchProtocol::SearchSyntax FileNameSearchProtocol::parseSearchSyntax(const QString optionSyntax, const SearchSyntax defaultSyntax)
{
    //  If SearchSyntax::Regex
    //     Pass the query expression "as is"
    //  If SearchSyntax::Phrase
    //     Escape Regex 'special characters' but allow flexible matching of whitespace
    //  If SearchSyntax::WordList
    //     Treat the pattern as a space separated list of words where the aim is to find
    //     a match for all of them.
    //  The external script can match phrases but not lists of words, in the case of an
    //  explicit syntax=wordlist use the internal code.

    SearchSyntax searchSyntax = defaultSyntax;

    if (QString::compare(optionSyntax, QLatin1String("regex"), Qt::CaseInsensitive) == 0) {
        searchSyntax = SearchSyntax::Regex;
    } else if (QString::compare(optionSyntax, QLatin1String("phrase"), Qt::CaseInsensitive) == 0) {
        searchSyntax = SearchSyntax::Phrase;
    } else if (QString::compare(optionSyntax, QLatin1String("wordlist"), Qt::CaseInsensitive) == 0) {
        searchSyntax = SearchSyntax::WordList;
    }
    return searchSyntax;
}

FileNameSearchProtocol::SearchSrcs FileNameSearchProtocol::parseSearchSrc(const QString optionSrc, const SearchSrc defaultSrcs)
{
    //  If SearchSrc::Internal
    //     Use the internal code
    //  If SearchSrc::External
    //     Call the external script
    //  If SearchSrc::ExternalThenInternal
    //     Use the external script and fall back to using the internal search if it fails.

    SearchSrcs srcs(defaultSrcs);

    if (QString::compare(optionSrc, QLatin1String("internal"), Qt::CaseInsensitive) == 0) {
        srcs = SearchSrc::Internal;
    } else if (QString::compare(optionSrc, QLatin1String("external"), Qt::CaseInsensitive) == 0) {
        srcs = SearchSrc::External;
    }
    return srcs;
}

//  Search for terms in the filename and then, if SearchContent set, in the body of the file
//  Return true if all the terms match
//  Potentially possible to use a single match with regex lookaheads here, as in (?=.*two)(?=.*one),
//  but the need to look in the filename and the content causes too much trouble.

static bool filenameContainsPattern(const KIO::UDSEntry &entry, QHash<QRegularExpression, int> &regexHash, bool isOrMode)
{
    QHash<QRegularExpression, int>::const_iterator i;
    bool matchedAny = false;
    bool matchedEverything = true;

    for (i = regexHash.constBegin(); i != regexHash.constEnd(); ++i) {
        if (regexHash.value(i.key()) == 0) {
            if (i.key().match(entry.stringValue(KIO::UDSEntry::UDS_NAME)).hasMatch()) {
                regexHash[i.key()]++;
                matchedAny = true;
            } else {
                matchedEverything = false;
            }
        }
    }

    return isOrMode ? matchedAny : matchedEverything;
}

static bool contentContainsPattern(const QUrl &url, QHash<QRegularExpression, int> &regexHash, bool isOrMode)
{
    auto fileContainsPattern = [&regexHash, isOrMode](const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            return false;
        }

        QHashIterator<QRegularExpression, int> regex(regexHash);
        QTextStream in(&file);
        QString window;
        const int maxLines = 5; // Adjust based on how many lines a phrase might span
        int currentLines = 0;
        bool matchedEverything = false;
        bool matchedAny = false;

        //  Need to concatenate lines to support multiline phrase searches.
        //  Just search across line boundaries, not paragraph boundaries.
        //  Surely not the best way of doing it, longer term should probably
        //  use the plaintextextractor as this copes with legacy (non unicode)
        //  encodings.

        while (!in.atEnd()) {
            const QString line = in.readLine();
            window.append(line);
            window.append(QLatin1Char('\n'));
            currentLines++;

            // If we exceed our line limit, trim the oldest line from the front
            if (currentLines > maxLines) {
                int firstNewline = window.indexOf(QLatin1Char('\n'));
                if (firstNewline != -1) {
                    window.remove(0, firstNewline + 1);
                    currentLines--;
                }
            }

            // Test regex against 'window'
            regex.toFront();
            matchedEverything = true;

            while (regex.hasNext()) {
                regex.next();
                if (regexHash.value(regex.key()) == 0) {
                    if (regex.key().match(window).hasMatch()) {
                        regexHash[regex.key()]++;
                        matchedAny = true;
                    } else {
                        matchedEverything = false;
                    }
                }
            }

            // OR mode and at least one word was found.
            if (isOrMode && matchedAny)
                return true;

            // AND mode and all words have been found.
            if (!isOrMode && matchedEverything)
                return true;
        }

        return isOrMode ? matchedAny : matchedEverything; // In AND mode, check if all regexes were hit across all lines
    };

    if (url.isLocalFile()) {
        return fileContainsPattern(url.toLocalFile());
    } else {
        QTemporaryFile tempFile;
        if (tempFile.open()) {
            const QString tempName = tempFile.fileName();
            KIO::Job *getJob = KIO::file_copy(url, QUrl::fromLocalFile(tempName), -1, KIO::Overwrite | KIO::HideProgressInfo);
            if (getJob->exec()) {
                // The non-local file was downloaded successfully.
                return fileContainsPattern(tempName);
            }
        }
    }

    return false;
}

bool FileNameSearchProtocol::match(const KIO::UDSEntry &entry, QHash<QRegularExpression, int> regexHash, const SearchOptions options)
{
    // Use OR mode search if flag set, if not use AND (default)
    const bool isOrMode = options.testFlag(SearchOption::MatchOr);
    // Search in filename
    bool matchedAny = filenameContainsPattern(entry, regexHash, isOrMode);

    // If filename didn't satisfy all/any terms, fallback to content search if requested
    if (options.testFlag(SearchOption::SearchContent) && !matchedAny) {
        const QUrl entryUrl(entry.stringValue(KIO::UDSEntry::UDS_URL));

        //  Don't want to content search /dev, /proc and /sys, don't even try to
        //  get the mimetype
        if (entryUrl.isLocalFile()) {
            const QString localPath(entryUrl.toLocalFile());
            for (auto dir : {QLatin1String("/dev/"), QLatin1String("/proc/"), QLatin1String("/sys/")}) {
                if (localPath.startsWith(dir)) {
                    return false;
                }
            }
        }

        //  TODO:
        //  mimeTypeForUrl doesn't give sensible results if the filename has a
        //  count appended (as when searching through a recentlyused: list)
        //  The content search fails in this case.

        QMimeDatabase mdb;
        QMimeType mimetype = mdb.mimeTypeForUrl(entryUrl);
        if (mimetype.inherits(QStringLiteral("text/plain"))) {
            matchedAny = contentContainsPattern(entryUrl, regexHash, isOrMode);
        }
    }

    return matchedAny;
}

//  Scan a pattern looking for single quotes. A quote within a word,
//  as in "xxx'x", is assumed to be an apostrope and backslash escaped

QString FileNameSearchProtocol::escapeApostrophes(const QString pattern)
{
    bool escaped = false;
    bool seenSpace = true;
    bool seenApostrophe = false;
    QString escapedPattern = QString();

    //  A rough heuristic, if we have a quote at the end of a phrase and it would be the only
    //  quote, escape it so it's treated as an apostrophe.

    int countSingleQuotes = 0;

    auto isEvenNumberOfQuotes = [&countSingleQuotes]() {
        return (countSingleQuotes % 2 == 0);
    };

    auto treatQuoteAsQuote = [&seenApostrophe, &countSingleQuotes, &escapedPattern](const QChar c) {
        if (seenApostrophe) {
            escapedPattern.append(QLatin1Char('\''));
            countSingleQuotes++;
            seenApostrophe = false;
        }
        escapedPattern.append(c);
    };

    auto treatQuoteAsApostrophe = [&seenApostrophe, &escapedPattern](const QChar c) {
        if (seenApostrophe) {
            escapedPattern.append(QLatin1String("\\'"));
            seenApostrophe = false;
        }
        escapedPattern.append(c);
    };

    for (const auto &c : pattern) {
        if (escaped) {
            escapedPattern.append(c);
            escaped = false;
            seenSpace = (c.isSpace() || c == QLatin1Char('_'));
            seenApostrophe = false;
        } else if (c == QLatin1Char('\\')) {
            treatQuoteAsApostrophe(c);
            escaped = true;
        } else if (c == QLatin1Char('\'')) {
            if (!seenSpace && !seenApostrophe) {
                seenApostrophe = true;
            } else {
                escapedPattern.append(QLatin1Char('\''));
                countSingleQuotes++;
            }
        } else if (c.isSpace() || c == QLatin1Char('_')) {
            if (isEvenNumberOfQuotes()) {
                treatQuoteAsApostrophe(c);
            } else {
                treatQuoteAsQuote(c);
            }
            seenSpace = true;
        } else {
            treatQuoteAsApostrophe(c);
            seenSpace = false;
        }
    }

    if (seenApostrophe) {
        if (isEvenNumberOfQuotes()) {
            escapedPattern.append(QLatin1String("\\'"));
        } else {
            escapedPattern.append(QLatin1Char('\''));
        }
        countSingleQuotes++;
    }

    return escapedPattern;
}

//  Split the search string on spaces into a list of terms, returning the terms
//  as keys in a QHash. Used with the SearchSyntax=WordList option.
//  Handle quoted phrases, accepting single or double quotes.
//  Backslashed quotes are treated as normal characters.
//  The handling of underscores mimics Baloo, where they are treated
//  as word separators. A search for Adventures_in_Wonderland works as
//  if it is a quoted phrase "Adventures in Wonderland".
QList<FileNameSearchProtocol::SearchTerm> FileNameSearchProtocol::parseSearchTerms(const QString &pattern, bool escape)
{
    QList<SearchTerm> terms;
    QString processedPattern = pattern;

    bool inSingleQuotes = false;
    bool inDoubleQuotes = false;
    bool escaped = false;
    bool currentNegated = false;
    bool currentNegatedFolder = false;
    bool atTokenStart = true;
    QString splitTerm;

    auto addTerm = [&terms, &splitTerm, &currentNegated, &currentNegatedFolder, &atTokenStart, escape]() {
        if (!splitTerm.isEmpty()) {
            QString processedTerm = splitTerm;
            if (escape) {
                processedTerm = escapePhrase(processedTerm);
            }
            terms.append(SearchTerm{processedTerm, currentNegated, currentNegatedFolder});
        }
        splitTerm.clear();
        currentNegated = false;
        currentNegatedFolder = false;
        atTokenStart = true;
    };

    for (int i = 0; i < processedPattern.length(); ++i) {
        const QChar c = processedPattern.at(i);
        if (escaped) {
            splitTerm.append(c);
            escaped = false;
            atTokenStart = false;
        } else if (c == QLatin1Char('\\')) {
            escaped = true;
            atTokenStart = false;
        } else if (c == QLatin1Char('-') && atTokenStart && !inSingleQuotes && !inDoubleQuotes && (i + 1 < processedPattern.length())
                   && !processedPattern.at(i + 1).isSpace()) {
            currentNegated = true;
            atTokenStart = false;

            if ((i + 2 < processedPattern.length() && !processedPattern.at(i + 2).isSpace()) && processedPattern.at(i + 1) == QLatin1Char('/')) {
                currentNegatedFolder = true;
                currentNegated = false;
                ++i;
            };
        } else if (c == QLatin1Char('\'') && !inDoubleQuotes) {
            // Check if this is an apostrophe inside a word (e.g., "Alice's").
            bool isApostrophe = (i > 0 && i + 1 < processedPattern.length() && !processedPattern.at(i - 1).isSpace() && !processedPattern.at(i + 1).isSpace());
            if (isApostrophe) {
                splitTerm.append(c);
            } else {
                if (inSingleQuotes) {
                    addTerm();
                }
                inSingleQuotes = !inSingleQuotes;
            }
            atTokenStart = false;
        } else if (c == QLatin1Char('"') && !inSingleQuotes) {
            if (inDoubleQuotes) {
                addTerm();
            }
            inDoubleQuotes = !inDoubleQuotes;
            atTokenStart = false;
        } else if (c.isSpace() && !inSingleQuotes && !inDoubleQuotes) {
            addTerm();
        } else {
            splitTerm.append(c);
            atTokenStart = false;
        }
    }

    addTerm();
    return terms;
}

QStringList FileNameSearchProtocol::splitWordList(const QString pattern, bool escape)
{
    QStringList wordList;
    const auto parsed = parseSearchTerms(pattern, escape);
    for (const auto &t : parsed) {
        wordList.append(t.negated ? (QLatin1Char('-') + t.pattern) : t.pattern);
    }
    return wordList;
}

KIO::WorkerResult FileNameSearchProtocol::listDir(const QUrl &url)
{
    listRootEntry();

    const QUrlQuery urlQuery(url);
    QString search = urlQuery.queryItemValue(QStringLiteral("search"), QUrl::FullyDecoded).trimmed();
    if (search.isEmpty()) {
        return KIO::WorkerResult::pass();
    }

    QUrl dirUrl = QUrl(urlQuery.queryItemValue(QStringLiteral("url"), QUrl::FullyDecoded));

    // TODO:
    // Sanitize the dirUrl just in case any query parameters get through.

    // Canonicalise the search base directory
    if (dirUrl.isLocalFile()) {
        const QString canonicalPath = QFileInfo(dirUrl.toLocalFile()).canonicalFilePath();
        if (!canonicalPath.isEmpty()) {
            dirUrl = QUrl::fromLocalFile(canonicalPath);
        }
    }

    const QString optionContent = urlQuery.queryItemValue(QStringLiteral("checkContent"));
    const QString optionHidden = urlQuery.queryItemValue(QStringLiteral("includeHidden"));
    const QString optionSyntax = urlQuery.queryItemValue(QStringLiteral("syntax"));
    const QString optionSrc = urlQuery.queryItemValue(QStringLiteral("src"));
    const QString optionDs = urlQuery.queryItemValue(QStringLiteral("ds")); // Extract deep search query parameter

    const bool deepSearchArchives = optionDs.contains(QStringLiteral("arch"));
    const bool deepSearchDocuments = optionDs.contains(QStringLiteral("docs"));
    const bool deepSearchMultimedia = optionDs.contains(QStringLiteral("media"));
    const bool useDeepSearch = deepSearchArchives || deepSearchDocuments || deepSearchMultimedia;

    SearchSrcs srcs = parseSearchSrc(optionSrc, SearchSrc::ExternalThenInternal);
    SearchOptions options = parseSearchOptions(optionContent, optionHidden, SearchOption::SearchFileName);
    // Setting default syntax to regex will break external search
    // when search terms contain special characters since no escaping will be done.
    SearchSyntax syntax = parseSearchSyntax(optionSyntax, SearchSyntax::WordList);

    // Check matchCase (default to case-insensitive if parameter is missing)
    if (urlQuery.queryItemValue(QStringLiteral("matchCase")) == QStringLiteral("1")) {
        options.setFlag(SearchOption::CaseSensitive);
    }

    // Check matchWord
    if (urlQuery.queryItemValue(QStringLiteral("matchWord")) == QStringLiteral("1")) {
        options.setFlag(SearchOption::MatchWord);
    }

    // Match mode: AND, OR
    const QString optionMode = urlQuery.queryItemValue(QStringLiteral("matchMode")); // "and" or "or"
    if (QString::compare(optionMode, QLatin1String("or"), Qt::CaseInsensitive) == 0) {
        options.setFlag(SearchOption::MatchOr);
    }

    // Choose CaseSensitive vs CaseInsensitive based on option flag.
    const auto caseOption = options.testFlag(SearchOption::CaseSensitive) ? QRegularExpression::NoPatternOption : QRegularExpression::CaseInsensitiveOption;

    //  Don't try to content search the /proc directory of Linux, you'll get ptrace
    //  failures in the log, similarly don't search /sys as this can hang.

    if (dirUrl.isLocalFile() && options.testFlag(SearchOption::SearchContent)) {
        for (auto dir : {"/dev", "/proc", "/sys"}) {
            if (dirUrl.toLocalFile() == QLatin1String(dir)) {
                return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                               i18nc("@info:status", "Invalid search location\nTrying to search the %1 directory", QLatin1String(dir)));
            }
        }
    }

    // -----------------------------------------------------------------
    // Detect if the query contains a multi-word phrase
    // -----------------------------------------------------------------
    bool hasPhrase = (syntax == SearchSyntax::Phrase);
    if (syntax == SearchSyntax::WordList && options.testFlag(SearchOption::SearchContent)) {
        // Test split terms without escaping to see if any token contains whitespace
        // (which indicates a quoted phrase like "alice in wonderland" within a wordlist)
        QStringList tempTerms = splitWordList(search, false);
        for (const QString &term : tempTerms) {
            if (term.contains(QRegularExpression(QStringLiteral("\\s")))) {
                hasPhrase = true;
                break;
            }
        }
    }

    if (hasPhrase) {
        qCDebug(KIO_FILENAMESEARCH)
            << "Multi-word phrase detected. Forcing internal search crawler to safely support cross-line matching without ripgrep memory overhead.";
        srcs = SearchSrc::Internal;
    }

    // Qt regex has different expectations compared to rg
    // so they need to be handled differently.
    QStringList termList;
    QStringList negatedTermList;
    QStringList rgTermList;
    QStringList rgNegatedTermList;
    QStringList findTermList; // used by 'find' utility
    QStringList findNegatedTermList;
    QStringList findNegatedFolderTermList;

    switch (syntax) {
    case SearchSyntax::Regex:
        termList = {search};
        rgTermList = {search};
        findTermList = {search};
        break;
    case SearchSyntax::Phrase:
        search = escapePhrase(search);
        termList = {search};
        rgTermList = {search};
        findTermList = {search};
        break;
    case SearchSyntax::WordList:
        // Fully escaped for internal crawler
        const auto parsedInternal = parseSearchTerms(search, true);
        for (const auto &t : parsedInternal) {
            if (t.negated) {
                negatedTermList.append(t.pattern);
            } else {
                termList.append(t.pattern);
            }
        }

        // Clean literals for rg and find
        const auto parsedExternal = parseSearchTerms(search, false);
        for (const auto &t : parsedExternal) {
            if (t.negated) {
                rgNegatedTermList.append(t.pattern);
                findNegatedTermList.append(t.pattern);
            } else if (t.negatedFolder) {
                findNegatedFolderTermList.append(t.pattern);
            } else {
                rgTermList.append(t.pattern);
                findTermList.append(t.pattern);
            }
        }

        break;
    }

    // Check the split up list of search terms or expressions to see whether they are valid
    // PCRE regex before executing long-running searches. If invalid, it returns an early error.
    auto invalidRegex = [](const QString &search, QString errorString) {
        qCWarning(KIO_FILENAMESEARCH) << "Invalid QRegularExpression/PCRE search pattern:" << search;
        errorString[0] = errorString[0].toUpper();
        return KIO::WorkerResult::fail(KIO::ERR_WORKER_DEFINED,
                                       i18nc("@info:status", "Invalid search query: '%1'\nExpected a regular expression: %2", search, errorString));
    };

    // Match word: when matchWord is set, wrap each individual term in \b first.
    if (options.testFlag(SearchOption::MatchWord)) {
        for (auto &term : termList) {
            term = QStringLiteral("\\b%1\\b").arg(term);
        }
    }

    for (auto term : termList) {
        const QRegularExpression regex(term, caseOption);
        if (!regex.isValid()) {
            return invalidRegex(regex.pattern(), regex.errorString());
        }
    }

#if !defined(Q_OS_WIN32)
    // Prefer using external tools if available.
    // Passes the pattern to searchDirWithExternalTool() (which invokes kio-filenamesearch-grep / ripgrep).
    // This path runs only when searching on local directories.
    if (dirUrl.isLocalFile() && srcs.testFlag(SearchSrc::External)) {
        QString rgPattern;
        QString rgOptions;
        QString rgExcludeContentSearch;
        QString rgExcludeFilenameSearch;

        // Base flags for commands that output regular text streams (like rg --files)
        // Must not contain --null since that will pass to next rg in pipeline
        // which will see null and think is a binary.
        // Base and pipe flags for rg (no --null needed since awk handles output formatting).

        // Because the filename pipeline(rg --files) and the content
        // pipeline(rg --files-with-matches feeding xargs -0) have different input / output requirements,
        // they should handle null-termination independently:
        // - Filename pipeline outputs newlines (\n) so intermediate rg filters can read them
        // as normal text lines, terminated by awk at the very end.
        // Content pipeline uses --null on rg --files-with-matches so that xargs -0 can consume
        // the file paths safely.

        // Flag -U is omitted on purpose since on ripgrep 15.2.0 and below, searching for a phrase
        // that contains regex such as "alice\sin\swonderland" will result in gigabytes of RAM
        // usage by the rg process. Memory usage scales with number of searched files.

        QString rgCommonFlags = QStringLiteral("--no-messages --follow --threads=2 --glob-case-insensitive");
        QString rgPipeFlags = QStringLiteral("--null --line-buffered %1").arg(rgCommonFlags);

        // Must be the same name as defined in kio-filenamesearch-grep
        QString rgBin = QStringLiteral("$SEARCH_BIN");

        // Since filenames can contain spaces, newlines, or weird symbols,
        // null-byte separation (\0) is the robust way to go.
        char sep = '\0';

        // Excluded file extensions. Should be used during content search.
        QStringList excludeExtensions = {QStringLiteral("bak")};

        // If Deep Search is enabled for specific categories, remove those extensions from exclusion:
        if (!deepSearchMultimedia) {
            excludeExtensions.append({QStringLiteral("aac"),
                                      QStringLiteral("avi"),
                                      QStringLiteral("flac"),
                                      QStringLiteral("mp3"),
                                      QStringLiteral("mp4"),
                                      QStringLiteral("mkv"),
                                      QStringLiteral("mov"),
                                      QStringLiteral("m4a"),
                                      QStringLiteral("ogg"),
                                      QStringLiteral("wav"),
                                      QStringLiteral("webm"),
                                      QStringLiteral("flv"),
                                      QStringLiteral("jpg"),
                                      QStringLiteral("jpeg"),
                                      QStringLiteral("png"),
                                      QStringLiteral("gif"),
                                      QStringLiteral("webp")});
        }

        if (!deepSearchArchives) {
            excludeExtensions.append({QStringLiteral("zip"),
                                      QStringLiteral("tar"),
                                      QStringLiteral("gz"),
                                      QStringLiteral("bz2"),
                                      QStringLiteral("xz"),
                                      QStringLiteral("7z"),
                                      QStringLiteral("rar")});
        }

        if (!deepSearchDocuments) {
            excludeExtensions.append({QStringLiteral("pdf"),
                                      QStringLiteral("epub"),
                                      QStringLiteral("docx"),
                                      QStringLiteral("xlsx"),
                                      QStringLiteral("pptx"),
                                      QStringLiteral("odt"),
                                      QStringLiteral("sqlite"),
                                      QStringLiteral("sqlite3")});
        }

        // Excluded files or folders. Should be used during filename and content search.
        // 'dosdevices', 'drive_c' excludes wine devices when hidden files are included.
        QStringList excludeFiles = {QStringLiteral("dosdevices"),
                                    QStringLiteral("drive_c"),
                                    QStringLiteral("sys"),
                                    QStringLiteral("proc"),
                                    QStringLiteral("dev")};

        const QString rgCase = options.testFlag(SearchOption::CaseSensitive) ? QStringLiteral("s") : QStringLiteral("i");
        const bool isModeAND = !options.testFlag(SearchOption::MatchOr);
        bool searchContent = options.testFlag(SearchOption::SearchContent);
        bool includeHiddenFiles = options.testFlag(SearchOption::IncludeHiddenFiles) || options.testFlag(SearchOption::IncludeHidden);
        bool includeHiddenFolders = options.testFlag(SearchOption::IncludeHiddenFolders) || options.testFlag(SearchOption::IncludeHidden);

        QStringList findExclusionsList;

        // Build excluded files for rg and find which have different regex requirements.
        // -name vs -path:
        //      In find, -name checks just the final component (basename) of the entry,
        //      whereas -path checks the entire relative path from . (such as ./a/b/folder).
        //      Works identically at any depth: -type d -name 'webinar' -prune
        //      matches ./webinar, ./sub/webinar, or ./a/b/webinar without needing */ prefixes.
        for (const QString &file : excludeFiles) {
            rgExcludeFilenameSearch += QStringLiteral(" -g '!**/%1/**'").arg(file);
            findExclusionsList.append(QStringLiteral("-type d -name '%1' -prune").arg(file));
        }

        // Filter excluded folders when -/ (minus/) is prepended to search token.
        // When folder name has spaces they should be replaced by user with underscores.
        const bool caseSensitive = options.testFlag(SearchOption::CaseSensitive);
        const QString pathPred = caseSensitive ? QStringLiteral("-path") : QStringLiteral("-ipath");
        const QString namePred = caseSensitive ? QStringLiteral("-name") : QStringLiteral("-iname");

        for (const QString &rawFolder : findNegatedFolderTermList) {
            QString folder = rawFolder;
            // Convert underscore into a single-char glob wildcard for find (-name/-iname/-path/-ipath)
            folder.replace(QRegularExpression(QStringLiteral("_")), QStringLiteral("?"));
            folder.replace(QLatin1String("'"), QLatin1String("'\\''"));

            if (folder.contains(QLatin1Char('/'))) {
                // Multi-segment folder pattern (e.g. a/b)
                const QString normalized = folder.startsWith(QLatin1String("./")) ? folder : QStringLiteral("*/%1").arg(folder);
                findExclusionsList.append(QStringLiteral("-type d %1 '%2' -prune").arg(pathPred, normalized));
            } else {
                // Single folder name or glob (e.g. webinar, folder*)
                findExclusionsList.append(QStringLiteral("-type d %1 '%2' -prune").arg(namePred, folder));
                rgExcludeFilenameSearch += QStringLiteral(" -g '!**/%1/**'").arg(folder);
            }
        }

        // Prune hidden files and/or folders based on search options
        if (!includeHiddenFiles) {
            findExclusionsList.append(QStringLiteral("-name '.*' -type f -prune"));
        }
        if (!includeHiddenFolders) {
            findExclusionsList.append(QStringLiteral("-name '.*' -type d -prune"));
        }

        QString findExclusions = findExclusionsList.join(QStringLiteral(" -o "));

        // If searching hidden files or folders, enable --hidden in rg
        if (includeHiddenFiles || includeHiddenFolders) {
            rgCommonFlags += QStringLiteral(" --hidden");
        }

        // To support special symbols (@, $, ^, etc.) as literal characters while still allowing \b and |
        // to function, the flag --fixed-strings should not be used. Instead escape the individual
        // search terms using Qt's regex escape mechanism before passing them to rg.
        // In ripgrep's default regex mode (-e), any special symbol that is escaped with a
        // backslash (e.g., \@, \^, \$) is treated strictly as a literal character.
        for (auto &term : rgTermList) {
            // Escape special regex symbols for rg engine first
            if (syntax != SearchSyntax::Regex) {
                term = escapePhrase(term);
            }

            // Apply matchWord boundaries second (so \b remains an active regex token).
            if (options.testFlag(SearchOption::MatchWord)) {
                term = QStringLiteral("\\b%1\\b").arg(term);
            }

            // Escape single quotes for the shell last.
            // This turns 'Alice's' into 'Alice'\''s' so the shell receives it safely.
            term.replace(QLatin1String("'"), QLatin1String("'\\''"));
        }

        for (auto &term : findTermList) {
            if (syntax != SearchSyntax::Regex) {
                term = escapeAwkRegex(term);
            }

            // Escape single quotes for the shell:
            // This replaces ' with '\'' so the shell safely handles apostrophes inside single-quoted scripts.
            term.replace(QLatin1String("'"), QLatin1String("'\\''"));
        }

        // -----------------------------------------------------------------
        // FILENAME Search Pipeline (using find)
        // Why not use rg --files piped to rg:
        // Issue 1:
        //      rg --files misses directories since it lists files only.
        //      If a user searches for a folder name (e.g., searching for a folder named "Projects"),
        //      rg --files will never output it. On the other hand, find lists both files and directories.
        // Issue 2:
        //      When piping 'rg --files' into another rg, ripgrep searches the entire path
        //      string (e.g., /home/me/Documents/file.txt). If search term is 'doc', rg will find a match
        //      for 'file.txt'.
        // Piped into awk, find handles directory traversal, while awk provides regex and logic filter.
        // -----------------------------------------------------------------
        // -L:
        //      follow symlinks (matching --follow)
        // . :
        //      start directory
        // -mindepth 1:
        //      Only evaluate files and folders inside the directory, skipping the root . node.
        //      Without this, no files will be found.
        // -not -path '*/.*':
        //      skip hidden files/folders unless includeHidden is true
        // -path '*/dosdevices' -prune:
        //      Matches the dosdevices directory and tells find (-prune) to stop going any deeper into it.
        // -o -print:
        //      Otherwise (-o), print the file/folder path.
        // find -L . -mindepth 1 ... -print:
        //      Recursively traverses the directory (following symlinks via -L), skips hidden files/folders
        //      and Wine dosdevices, and outputs every file and directory path as a flat list.
        // awk -F'/' '{ filename = $NF; if (tolower(filename) ~ /.../) print $0 }':
        //      Splits each path by the slash character (/) and isolates only the final segment ($NF),
        //      which represents the actual filename or folder name. It then checks if search term matches
        //      that filename (case-insensitively using tolower()) and prints the full path only
        //      if the filename itself matches.
        // awk 'BEGIN { ORS="\0" } !seen[$0]++':
        //      Deduplicates the output and separates each result with a null byte (\0), which is
        //      the exact format QProcess expects to stream items into Dolphin.
        // IGNORECASE vs tolower():
        //      IGNORECASE is a non-standard extension exclusive to GNU awk (gawk).
        //      Many Linux distributions (such as Debian and Ubuntu derivatives) use mawk as their
        //      default /usr/bin/awk. When mawk encounters IGNORECASE = 1, it throws a
        //      syntax/runtime error and aborts the pipeline.
        //      tolower(), on the other hand, is a mandatory part of the POSIX awk standard,
        //      ensuring it works across gawk, mawk, BSD awk, and BusyBox awk on every Linux distro.
        // Word start (\b) becomes: (^|[^[:alnum:]_])
        // Word end (\b) becomes: ([^[:alnum:]_]|$)

        QString findFlags = QStringLiteral("-L . -mindepth 1");
        QString filenamePipeline = QStringLiteral("find %1 \\( %2 \\) -o -print 2>/dev/null").arg(findFlags, findExclusions);

        const bool matchWord = options.testFlag(SearchOption::MatchWord);
        const QString target = !caseSensitive ? QStringLiteral("tolower(filename)") : QStringLiteral("filename");
        QString awkCond;

        auto buildAwkExpr = [&caseSensitive, matchWord](const QString &term) -> QString {
            const QString cleanTerm = !caseSensitive ? term.toLower() : term;
            // Equivalent to \bword\b
            return matchWord ? QStringLiteral("(^|[^[:alnum:]_])(%1)([^[:alnum:]_]|$)").arg(cleanTerm) : cleanTerm;
        };

        auto awkMatch = [&target](const QString &expr, bool negated) -> QString {
            const QString cond = QStringLiteral("%1 ~ /%2/").arg(target, expr);
            return negated ? QStringLiteral("!(%1)").arg(cond) : cond;
        };

        if (isModeAND) {
            QStringList conditions;
            for (const QString &term : findTermList) {
                conditions.append(awkMatch(buildAwkExpr(term), false));
            }
            for (const QString &term : findNegatedTermList) {
                conditions.append(awkMatch(buildAwkExpr(term), true));
            }
            awkCond = conditions.join(QStringLiteral(" && "));
        } else {
            QStringList positiveExprs;
            QStringList parts;

            for (const QString &term : findTermList) {
                positiveExprs.append(buildAwkExpr(term));
            }
            if (!positiveExprs.isEmpty()) {
                parts.append(awkMatch(positiveExprs.join(QLatin1Char('|')), false));
            }
            for (const QString &term : findNegatedTermList) {
                parts.append(awkMatch(buildAwkExpr(term), true));
            }
            awkCond = parts.join(QStringLiteral(" && "));
        }

        // Guard against an empty condition like when a user
        // will slowly type a " which will trigger an error.
        if (awkCond.isEmpty()) {
            return KIO::WorkerResult::pass();
        }

        // Pipe 'find' output into awk using standard tolower() instead of IGNORECASE
        filenamePipeline += QStringLiteral(" | awk -F'/' '{ filename = $NF; if (%1) print $0 }'").arg(awkCond);

        // -----------------------------------------------------------------
        // CONTENT Search Pipeline (if requested)
        // -----------------------------------------------------------------
        QString contentPipeline;
        if (searchContent) {
            // Build exclusion string from a list for content search.
            // Since a content search is normally done in a text format,
            // exclude most used media file extensions to speed up the search since
            // rg will not properly detect them. Use 'rg --files' to check what rg will search in.
            rgExcludeContentSearch = QStringLiteral(" -g '!*.{%1}'").arg(excludeExtensions.join(QLatin1Char(',')));

            // Also add exclusions used in a filename search.
            rgExcludeContentSearch += rgExcludeFilenameSearch;

            if (isModeAND) {
                QString include_null = (rgTermList.size() > 1) ? QStringLiteral("--null") : QStringLiteral("");

                // AND mode: Requires chaining via xargs so files must contain term1 AND term2.
                // Add --null here so rg --files-with-matches outputs null-terminated paths for xargs -0.
                // Adding --null when is only one term, will produce multiple results when term is in
                // filename and also contents, since xarg won't be added.
                contentPipeline = QStringLiteral("%1 %2 --files-with-matches %3 %4 -%5 '%6' .")
                                      .arg(rgBin)
                                      .arg(include_null)
                                      .arg(rgCommonFlags)
                                      .arg(rgExcludeContentSearch)
                                      .arg(rgCase)
                                      .arg(rgTermList.first());

                for (int i = 1; i < rgTermList.size(); ++i) {
                    contentPipeline +=
                        QStringLiteral(" | xargs -0 -r %1 %2 --files-with-matches -%3 '%4'").arg(rgBin).arg(rgPipeFlags).arg(rgCase).arg(rgTermList[i]);
                }
            } else {
                // OR mode: A single rg with joined terms using (|)
                QString joinTerms = rgTermList.join(QStringLiteral("|"));
                contentPipeline = QStringLiteral("%1 --files-with-matches %2 %3 -%4 '%5' .")
                                      .arg(rgBin)
                                      .arg(rgCommonFlags)
                                      .arg(rgExcludeContentSearch)
                                      .arg(rgCase)
                                      .arg(joinTerms);
            }
        }

        // -----------------------------------------------------------------
        // Combine pipelines and stream uniquely via awk
        // -----------------------------------------------------------------
        if (searchContent) {
            // Group both pipelines, pipe into awk to deduplicate on-the-fly while keeping line-buffering.
            // Tell awk to use a null byte (\0) as its output record separator (ORS="\0") instead of a newline.
            // Run both pipelines concurrently using { %1 & %2 & } or sequential { %1; %2; }
            // to speed up the search with no major impact on disk I/O due to system caching.
            // IMPORTANT: using parallel mode with & leaves lingering processes
            // if search is restarted mid-way or stopped.
            rgPattern = QStringLiteral("{ %1; %2; } | awk 'BEGIN { ORS=\"\\0\" } !seen[$0]++'").arg(filenamePipeline, contentPipeline);
        } else {
            rgPattern = QStringLiteral("%1 | awk 'BEGIN { ORS=\"\\0\" } !seen[$0]++'").arg(filenamePipeline);
        }

        // When flag --content-pipeline is used, kio-filenamesearch-grep will run rg in a shell 'sh -c "$2" &'
        // otherwise 'exec "$SEARCH_BIN" $OPTIONS $EXCL $REQUIRED_OPTIONS -e "$2" .'
        // Shell is not ideal since risks leaving rg running if user stops the search on a large folder,
        // but is needed to pipeline rg and xargs in order to support multiple AND search terms
        // or to search in filenames, and filenames and file contents.
        if (useDeepSearch) {
            rgOptions = QStringLiteral("--content-pipeline --deep-search");
        } else {
            rgOptions = QStringLiteral("--content-pipeline");
        }

        KIO::WorkerResult result = searchDirWithExternalTool(dirUrl, rgPattern, rgOptions, sep);
        if (result.error() == KIO::ERR_UNSUPPORTED_ACTION) {
            if (srcs.testFlag(SearchSrc::Internal)) {
                qCDebug(KIO_FILENAMESEARCH) << "External tool not available. Fall back to KIO.";
            } else {
                qCDebug(KIO_FILENAMESEARCH) << "External tool not available. Test fails.";
                return KIO::WorkerResult::fail(KIO::ERR_CANNOT_LAUNCH_PROCESS, QStringLiteral("External tool not available"));
            }
        } else {
            return result;
        }
    }
#endif

    // Populates regexHash for the internal C++ recursive crawler when external tools
    // aren't used or when searching non-local URLs.
    if (srcs.testFlag(SearchSrc::Internal)) {
        qCDebug(KIO_FILENAMESEARCH) << "SearchSrc::Internal";
        std::set<QString> iteratedDirs;
        std::queue<QUrl> pendingDirs;
        QHash<QRegularExpression, int> regexHash;

        for (auto term : termList) {
            const QRegularExpression regex(term, caseOption);
            if (regex.isValid()) {
                regexHash[regex] = 0;
            }
        }

        const QString canonicalRoot = dirUrl.isLocalFile() ? QFileInfo(dirUrl.toLocalFile()).canonicalFilePath() : QString();
        const QString searchRoot = canonicalRoot.isEmpty() ? dirUrl.path() : canonicalRoot;
        searchDir(dirUrl, searchRoot, regexHash, options, iteratedDirs, pendingDirs);

        while (!pendingDirs.empty()) {
            const QUrl pendingUrl = pendingDirs.front();
            pendingDirs.pop();
            searchDir(pendingUrl, searchRoot, regexHash, options, iteratedDirs, pendingDirs);
        }
    }

    return KIO::WorkerResult::pass();
}

void FileNameSearchProtocol::searchDir(const QUrl &dirUrl,
                                       const QString &searchRoot,
                                       const QHash<QRegularExpression, int> &regexHash,
                                       const SearchOptions options,
                                       std::set<QString> &iteratedDirs,
                                       std::queue<QUrl> &pendingDirs)
{
    //  If the directory is flagged in the iteratedDirs set, it has already been searched.
    //  Return to avoid circular recursion into symlinks.

    const QString dirPath = ensureTrailingSlash(QUrl(dirUrl).path());

    if (hasBeenVisited(dirPath, iteratedDirs)) {
        return;
    }

    //  Check whether the directory is local, it may be a smb://share url, if not, let
    //  KIO::listRecursive handle it. If it is local and not readable, return.
    if (dirUrl.isLocalFile()) {
        QFileInfo dirInfo(dirPath);
        if (!dirInfo.isReadable()) {
            return;
        }
    }

    KIO::ListJob::ListFlags listFlags = KIO::ListJob::ListFlag::ExcludeDotAndDotDot;
    if (options.testAnyFlags(SearchOption::IncludeHidden)) {
        listFlags |= KIO::ListJob::ListFlag::IncludeHidden;
    }
    KIO::ListJob *listJob = KIO::listRecursive(dirUrl, KIO::HideProgressInfo, listFlags);

    connect(this, &QObject::destroyed, listJob, [listJob]() {
        listJob->kill();
    });

    connect(listJob, &KIO::ListJob::entries, this, [&](KJob *, const KIO::UDSEntryList &list) {
        if (listJob->error()) {
            qCWarning(KIO_FILENAMESEARCH) << "Searching failed:" << listJob->errorText();
            return;
        }

        QUrl entryUrl(dirUrl);
        const QString path = ensureTrailingSlash(entryUrl.path());

        //  Don't content index /dev, /proc or /sys
        for (auto dir : {QLatin1String("/dev/"), QLatin1String("/proc/"), QLatin1String("/sys/")}) {
            if (path.startsWith(dir)) {
                return;
            }
        }

        for (auto entry : list) {
            if (wasKilled()) { // File-by-file searches may take some time, call wasKilled before each file
                listJob->kill();
                return;
            }

            // Create a KFileItem that assumes dirUrl is a folder and delays mimetype resolution.
            const KFileItem item(entry, dirUrl, true, true);

            // UDS_NAME is e.g. "foo/bar/somefile.txt"
            const QString leaf = path + item.name();

            // Skip Wine dosdevices. Without this, all mounted drives will be searched
            // if a Wine prefix maps to it. Searching for installed Wine apps still works.
            if (leaf.contains(QLatin1String("/dosdevices/"))) {
                continue;
            }

            if (!hasBeenVisited(leaf, iteratedDirs)) {
                entryUrl.setPath(leaf);

                const QString urlStr = entryUrl.toDisplayString();
                entry.replace(KIO::UDSEntry::UDS_URL, urlStr);

                const QString fileName = entryUrl.fileName();
                entry.replace(KIO::UDSEntry::UDS_NAME, fileName);

                if (item.isDir()) {
                    // Push the symlink destination into the queue, leaving the decision
                    // of whether to actually search the folder to later

                    // However only do this if the symlink is not hidden or IncludeHiddenFolders is set
                    // If the folder is hidden, add it to iteratedDirs to stop it being explored
                    // (Assume ListRecursive returns the folder name before exploring the folder).

                    if (item.isReadable() && (!item.isHidden() || options.testFlag(SearchOption::IncludeHiddenFolders))) {
                        const QString linkDest = entry.stringValue(KIO::UDSEntry::UDS_LINK_DEST);
                        const QString basePath = dirUrl.toLocalFile();

                        if (!linkDest.isEmpty()) {
                            if (dirUrl.isLocalFile()) {
                                // Only follow links to folders inside the search folder or the home
                                // folder, and never back up to the search folder or a parent of it.
                                // Other links, such as the drive letters of a Wine prefix (Z: links
                                // to /), would take the search far outside the folder.
                                static const QString home = QFileInfo(QDir::homePath()).canonicalFilePath();
                                const QString target = QFileInfo(leaf).canonicalFilePath();
                                const bool withinAllowed = isInside(target, searchRoot) || (home != QLatin1String("/") && isInside(target, home));
                                if (!target.isEmpty() && withinAllowed && !isSameOrInside(searchRoot, target)) {
                                    pendingDirs.push(QUrl::fromLocalFile(target));
                                }
                            } else {
                                pendingDirs.push(entryUrl.resolved(QUrl(linkDest)));
                            }
                        }
                    } else {
                        iteratedDirs.insert(leaf);
                    }

                    //  There's no point in trying to search content if the entry is a folder so drop
                    //  the SearchContent flag.

                    SearchOptions folderOptions = options;
                    folderOptions.setFlag(SearchOption::SearchContent, false);

                    //  UDS_DISPLAY_NAME is e.g. "foo/bar/somefile.txt"

                    if ((!item.isHidden() || options.testFlag(SearchOption::IncludeHiddenFiles)) && match(entry, regexHash, folderOptions)) {
                        entry.replace(KIO::UDSEntry::UDS_DISPLAY_NAME, fileName);
                        listEntry(entry);
                    }

                } else if ((!item.isHidden() || options.testFlag(SearchOption::IncludeHiddenFiles)) && match(entry, regexHash, options)) {
                    entry.replace(KIO::UDSEntry::UDS_DISPLAY_NAME, fileName);
                    listEntry(entry);
                }
            }
        }
    });

    listJob->exec();
    // Mark the folder when finished
    iteratedDirs.insert(dirPath);
}

#if !defined(Q_OS_WIN32)

KIO::WorkerResult FileNameSearchProtocol::searchDirWithExternalTool(const QUrl &dirUrl, const QString pattern, const QString options, const char sep)
{
    qCDebug(KIO_FILENAMESEARCH) << "searchDirWithExternalTool dir:" << dirUrl << "pattern:" << pattern;

    const QString programName = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("kio_filenamesearch/kio-filenamesearch-grep"));
    if (programName.isEmpty()) {
        const QString message = QStringLiteral("kio_filenamesearch/kio-filenamesearch-grep not found in ")
            + QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation).join(QLatin1Char(':'));
        qCWarning(KIO_FILENAMESEARCH) << message;
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_LAUNCH_PROCESS, message);
    }

    QProcess process;
    process.setProgram(programName);
    process.setWorkingDirectory(dirUrl.toLocalFile());
    process.setArguments({QStringLiteral("--run"), pattern, options});

    qCDebug(KIO_FILENAMESEARCH) << "Start" << process.program() << "args:" << process.arguments() << "in:" << process.workingDirectory();
    process.start(QIODeviceBase::ReadWrite | QIODeviceBase::Unbuffered);
    if (!process.waitForStarted()) {
        qCWarning(KIO_FILENAMESEARCH) << programName << "failed to start:" << process.errorString();
        return KIO::WorkerResult::fail(KIO::ERR_CANNOT_LAUNCH_PROCESS, QStringLiteral("%1: %2").arg(programName, process.errorString()));
    }
    // Explicitly close the write channel, to avoid some tools waiting for input (e.g. ripgrep, when no path is given on cmdline)
    process.closeWriteChannel();
    qCDebug(KIO_FILENAMESEARCH) << "Close STDIN.";

    QDir rootDir(dirUrl.path());
    QUrl url(dirUrl);
    QByteArray output;

    auto sendMatch = [this, &rootDir, &url](const QString &result) {
        qCDebug(KIO_FILENAMESEARCH) << "RESULT:" << result;
        QString relativePath = rootDir.cleanPath(result);
        QString fullPath = rootDir.filePath(relativePath);
        url.setPath(fullPath);
        KIO::UDSEntry uds;
        const QString fileName = url.fileName();
        KIOExtras::insertStrings(uds,
                                 {
                                     {KIO::UDSEntry::UDS_NAME, fileName},
                                     {KIO::UDSEntry::UDS_DISPLAY_NAME, fileName},
                                     {KIO::UDSEntry::UDS_URL, url.url()},
                                     {KIO::UDSEntry::UDS_LOCAL_PATH, fullPath},
                                 });
        listEntry(uds);
    };

    do {
        // Check if Dolphin/KIO has requested a cancellation
        if (wasKilled() && process.state() != QProcess::ProcessState::NotRunning) {
            qCDebug(KIO_FILENAMESEARCH) << "Search canceled by user. Terminating external process...";

            // Send SIGTERM so the shell script's trap catches it and cleans up its children
            process.terminate();

            // IMPORTANT: The 500ms grace period ensures the helper script has enough time
            // to execute its cleanup trap cleanly.
            if (!process.waitForFinished(500)) {
                // If it still hasn't exited, force-kill as a last resort
                process.kill();
            }

            return KIO::WorkerResult::fail(KIO::ERR_USER_CANCELED, QStringLiteral("Search canceled"));
        }

        // Wait for output with a short timeout (100ms) so we can re-check wasKilled() regularly
        if (!process.waitForReadyRead(100)) {
            continue;
        }

        output.append(process.readAllStandardOutput());
        int begin = 0;

        while (begin < output.size()) {
            const int end = output.indexOf(sep, begin);
            if (end < 0) {
                // incomplete output, wait for more
                break;
            }

            if (end > begin) {
                QString s = QString::fromUtf8(output.mid(begin, end - begin));
                sendMatch(s);
            }

            begin = end + 1;
        }

        if (begin < output.size()) {
            output = output.mid(begin);
        } else {
            output.clear();
        }
    } while (process.state() == QProcess::Running);

    if (!output.isEmpty()) {
        qCDebug(KIO_FILENAMESEARCH) << "STDOUT:" << output;
        QString s = QString::fromUtf8(output);
        sendMatch(s);
    }

    const QString errors = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    if (!errors.isEmpty()) {
        qCWarning(KIO_FILENAMESEARCH) << "STDERR:" << errors;
    }

    const int code = process.exitCode();
    qCDebug(KIO_FILENAMESEARCH) << programName << "stopped. Exit code:" << code;

    if (process.exitStatus() == QProcess::CrashExit) {
        qCWarning(KIO_FILENAMESEARCH) << "Crash exit:" << process.errorString();
        return KIO::WorkerResult::fail(KIO::ERR_UNKNOWN, QStringLiteral("%1: %2").arg(programName, process.errorString()));
    } else {
        if (code == 127) {
            qCDebug(KIO_FILENAMESEARCH) << "Search tool not found.";
            return KIO::WorkerResult::fail(KIO::ERR_UNSUPPORTED_ACTION);
        }
        if (code == 0 || errors.isEmpty()) {
            // `rg` returns 1 when no match, and 2 when it encounters broken links or no permission to read
            // a file, even if we suppressed the error message with `--no-messages`. We don't want to fail
            // in these cases.
            qCDebug(KIO_FILENAMESEARCH) << "Search success.";
            return KIO::WorkerResult::pass();
        } else {
            qCWarning(KIO_FILENAMESEARCH) << "Search failed. " << process.errorString();
            return KIO::WorkerResult::fail(
                KIO::ERR_UNKNOWN,
                i18nc("@info:%1 is the program used to do the search", "%1 failed, exit code: %2, error messages: %3", programName, code, errors));
        }
    }
}

#endif // !defined(Q_OS_WIN32)

extern "C" int Q_DECL_EXPORT kdemain(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    if (argc != 4) {
        qCDebug(KIO_FILENAMESEARCH) << "Usage: kio_filenamesearch protocol domain-socket1 domain-socket2";
        return -1;
    }

    FileNameSearchProtocol worker(argv[2], argv[3]);
    worker.dispatchLoop();

    return 0;
}

} // namespace FileNameSearch

#include "kio_filenamesearch.moc"
#include "moc_kio_filenamesearch.cpp"
