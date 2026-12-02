/* Copyright 2022 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include <errno.h>
#include <locale.h>
#if !OS_WASM
#include <synctex_parser.h>
#include <synctex_parser_advanced.h>
#endif
#include "base/Win.h"
#include "base/File.h"
#include "base/Zip.h"

#include "gui/UIModels.h"

#include "DocController.h"
#include "EngineBase.h"
#include "PdfSync.h"
#include "ProgressUpdateUI.h"
#include "TextSelection.h"
#include "TextSearch.h"

#if OS_WASM

// A browser tab has no TeX editor to sync with, so none of the parser is built.

Synchronizer::Synchronizer(Str syncFilePathIn, Str pdffilename) {
    syncFilePath = str::Dup(syncFilePathIn);
    pdfPath = str::Dup(pdffilename);
}

Synchronizer::~Synchronizer() {
    str::Free(syncFilePath);
    str::Free(pdfPath);
}

int Synchronizer::Create(Str, EngineBase* engine, Synchronizer** sync) {
    if (!sync || !engine) {
        return PDFSYNCERR_INVALID_ARGUMENT;
    }
    *sync = nullptr;
    return PDFSYNCERR_SYNCFILE_NOTFOUND;
}

void DeleteSyncTempFiles() {}

#else

// size of the mark highlighting the location calculated by forward-search
constexpr int kMarkSize = 10;
// maximum error in the source file line number when doing forward-search
constexpr int kEpsilonLine = 5;
// Minimal error distance^2 between a point clicked by the user and a PDF mark
constexpr int kPdfsyncEpsilonSquare = 800;
// Minimal vertical distance
constexpr int kPdfsyncEpsilonY = 20;

struct PdfsyncFileIndex {
    int start, end; // first and one-after-last index of lines associated with a file
};

struct PdfsyncLine {
    UINT record = 0; // index for mapping line(s) to point(s)
    int file = 0;    // index into srcfiles
    UINT line = 0;
    UINT column = 0;
};

struct PdfsyncPoint {
    UINT record; // index for mapping point(s) to line(s)
    UINT page, x, y;
};

// Synchronizer based on .pdfsync file generated with the pdfsync tex package
struct Pdfsync : Synchronizer {
    Pdfsync(Str syncfilename, Str pdffilename, EngineBase* engine)
        : Synchronizer(syncfilename, pdffilename), engine(engine) {
        ReportIf(!str::EndsWithI(syncfilename, StrL(".pdfsync")));
    }

    int DocToSource(int pageNo, Point pt, Str& filename, int* line, int* col) override;
    int SourceToDoc(Str srcfilename, int line, int col, int* page, Vec<Rect>& rects) override;

    int RebuildIndexIfNeeded();
    UINT SourceToRecord(Str srcfilename, int line, int col, Vec<int>& records);

    EngineBase* engine;              // needed for converting between coordinate systems
    StrVec srcfiles;                 // source file names
    Vec<PdfsyncLine> lines;          // record-to-line mapping
    Vec<PdfsyncPoint> points;        // record-to-point mapping
    Vec<PdfsyncFileIndex> fileIndex; // start and end of entries for a file in <lines>
    Vec<int> sheetIndex;             // start of entries for a sheet in <points>
};

#if !OS_WASM
static Str TrimTex(Str s) {
    str::TrimAny(s, " \t");
    while (len(s) && str::IsWs(s.s[len(s) - 1])) {
        s.len--;
    }
    return s;
}

// Consume a balanced argument. A missing closing delimiter leaves the input untouched.
static Str TakeTexGroup(Str& rest, char open, char close) {
    if (len(rest) == 0 || rest.s[0] != open) {
        return {};
    }
    int depth = 1;
    for (int i = 1; i < len(rest); i++) {
        char c = rest.s[i];
        if (c == '\\') {
            i++;
        } else if (c == open) {
            depth++;
        } else if (c == close && --depth == 0) {
            Str arg(rest.s + 1, i - 1);
            rest = TrimTex(Str(rest.s + i + 1, len(rest) - i - 1));
            return arg;
        }
    }
    return {};
}

struct TexSyncLine {
    Str text;
    Str command;
    Str arg;
    Str heading;
    int boundary = 0; // +1 opens an environment, -1 closes it
    bool skip = false;
    bool inlineText = false;
    bool conditional = false;
};

static bool IsTexLetter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static TexSyncLine ParseTexSyncLine(Str text) {
    for (int i = 0; i < len(text); i++) {
        if (text.s[i] == '\\') {
            i++;
        } else if (text.s[i] == '%') {
            text.len = i;
            break;
        }
    }
    TexSyncLine line{TrimTex(text)};
    Str rest = line.text;
    if (len(rest) == 0 || rest.s[0] != '\\') {
        line.skip = len(rest) == 0;
        return line;
    }
    int end = 1;
    while (end < len(rest) && IsTexLetter(rest.s[end])) {
        end++;
    }
    line.command = Str(rest.s + 1, end - 1);
    rest = TrimTex(Str(rest.s + end, len(rest) - end));
    str::TrimPrefix(rest, StrL("*"));
    TakeTexGroup(rest, '[', ']');
    line.arg = TakeTexGroup(rest, '{', '}');
    if (line.arg && (str::Eq(line.command, StrL("begin")) || str::Eq(line.command, StrL("end")))) {
        line.heading = TakeTexGroup(rest, '[', ']');
        while (str::TrimPrefix(rest, StrL("\\label"))) {
            if (!TakeTexGroup(rest, '{', '}').s) {
                break;
            }
        }
        line.boundary = str::Eq(line.command, StrL("begin")) ? 1 : -1;
        line.inlineText = len(rest) > 0;
    }
    line.skip = len(rest) == 0 && (str::Eq(line.command, StrL("label")) || str::Eq(line.command, StrL("centering")) ||
                                   str::Eq(line.text, StrL("\\par")));
    return line;
}

struct TexSyncSource {
    Str path;
    Str data;
    i64 stamp = 0;
    Vec<TexSyncLine> lines;

    ~TexSyncSource() {
        str::Free(path);
        str::Free(data);
    }

    void Load(Str src) {
        FILETIME modified{};
        i64 size = file::GetSize(src, &modified);
        i64 time = (i64)FileTimeToU64(modified);
        if (str::Eq(path, src) && stamp == time && len(data) == size) {
            return;
        }
        VecReset(lines);
        str::Free(data);
        data = {};
        str::ReplaceWithCopy(&path, src);
        stamp = time;
        if (size <= 0 || size >= INT_MAX) {
            return;
        }
        data = file::ReadFile(src);
        Str rest = data;
        str::TrimPrefix(rest, StrL("\xef\xbb\xbf"));
        Str raw, literal;
        while (str::NextLine(rest, raw, rest)) {
            TexSyncLine line = ParseTexSyncLine(raw);
            if (literal) {
                if (line.boundary == -1 && str::Eq(line.arg, literal)) {
                    literal = {};
                } else {
                    line = {raw};
                    line.skip = str::Eq(literal, StrL("comment")) || len(TrimTex(raw)) == 0;
                }
            } else if (line.boundary == 1 &&
                       (str::Eq(line.arg, StrL("verbatim")) || str::Eq(line.arg, StrL("verbatim*")) ||
                        str::Eq(line.arg, StrL("lstlisting")) || str::Eq(line.arg, StrL("comment")))) {
                literal = line.arg;
            }
            VecAppend(lines, line);
        }
        // A nearby active branch can print the same sentence as an inactive one.
        // Only mark paired conditional blocks; macro names may also start with "if".
        int depth = 0;
        for (int i = len(lines) - 1; i >= 0; i--) {
            auto& item = lines[i];
            if (str::Eq(item.command, StrL("fi"))) {
                depth++;
            }
            if (depth) {
                item.conditional = true;
                if (str::StartsWith(item.command, StrL("if"))) {
                    depth--;
                }
            }
        }
    }

    int BodyLine(int line, int step) const {
        Vec<Str> nested;
        for (int i = line - 1 + step; i >= 0 && i < len(lines); i += step) {
            const TexSyncLine& item = lines[i];
            if (item.boundary == step) {
                if (item.inlineText) {
                    return i + 1;
                }
                VecAppend(nested, item.arg);
            } else if (item.boundary == -step) {
                if (step < 0 && item.inlineText) {
                    return i + 1;
                }
                if (len(nested) == 0 || !str::Eq(VecPop(nested), item.arg)) {
                    break;
                }
                if (item.inlineText) {
                    return i + 1;
                }
            } else if (!item.skip) {
                return i + 1;
            }
        }
        return line;
    }
};

// Synchronizer based on .synctex file generated with SyncTex
struct SyncTex : Synchronizer {
    SyncTex(Str syncfilename, Str pdffilename, EngineBase* engineIn) : Synchronizer(syncfilename, pdffilename) {
        engine = engineIn;
        scanner = nullptr;
        ReportIf(!str::EndsWithI(syncfilename, StrL(".synctex")));
    }

    ~SyncTex() override { synctex_scanner_free(scanner); }

    int DocToSource(int pageNo, Point pt, Str& filename, int* line, int* col) override;
    int SourceToDoc(Str srcfilename, int line, int col, int* page, Vec<Rect>& rects) override;

    int RebuildIndexIfNeeded();

    EngineBase* engine; // needed for converting between coordinate systems
    synctex_scanner_p scanner;
    TexSyncSource source;
};
#endif

static i64 GetSyncFileTimestamp(Str path) {
    FILETIME ft = file::GetModificationTime(path);
    return (i64)FileTimeToU64(ft);
}

// Use the newer .synctex or .synctex.gz timestamp; the scanner always stores .synctex.
i64 Synchronizer::SyncFileTimestamp() const {
    i64 stamp = GetSyncFileTimestamp(syncFilePath);
    if (str::EndsWithI(syncFilePath, StrL(".synctex"))) {
        i64 gzStamp = GetSyncFileTimestamp(str::JoinTemp(syncFilePath, StrL(".gz")));
        stamp = std::max(stamp, gzStamp);
    }
    return stamp;
}

Synchronizer::Synchronizer(Str syncFilePathIn, Str pdffilename) {
    syncFilePath = str::Dup(syncFilePathIn);
    pdfPath = str::Dup(pdffilename);
    syncfileTimestamp = SyncFileTimestamp();
}

Synchronizer::~Synchronizer() {
    str::Free(syncFilePath);
    str::Free(pdfPath);
}

bool Synchronizer::NeedsToRebuildIndex() {
    // Keep failed rebuilds dirty; timestamps can change in either direction.
    if (!needsToRebuildIndex) {
        needsToRebuildIndex = SyncFileTimestamp() != syncfileTimestamp;
    }
    return needsToRebuildIndex;
}

int Synchronizer::MarkIndexWasRebuilt() {
    needsToRebuildIndex = false;
    syncfileTimestamp = SyncFileTimestamp();
    return PDFSYNCERR_SUCCESS;
}

Str Synchronizer::PrependDir(Str filename) const {
    TempStr dir = path::GetDirTemp(syncFilePath);
    return path::Join(dir, filename);
}

TempStr Synchronizer::PrependDirTemp(Str filename) const {
    TempStr dir = path::GetDirTemp(syncFilePath);
    return path::JoinTemp(dir, filename);
}

int Synchronizer::Create(Str pdffilename, EngineBase* engine, Synchronizer** sync) {
    if (!sync || !engine) {
        return PDFSYNCERR_INVALID_ARGUMENT;
    }

    if (!str::EndsWithI(pdffilename, StrL(".pdf"))) {
        return PDFSYNCERR_INVALID_ARGUMENT;
    }

    TempStr basePath = path::GetPathNoExtTemp(pdffilename);

    // Check if a PDFSYNC file is present
    TempStr syncFile = str::JoinTemp(basePath, StrL(".pdfsync"));
    if (file::Exists(syncFile)) {
        *sync = new Pdfsync(syncFile, pdffilename, engine);
        return *sync ? PDFSYNCERR_SUCCESS : PDFSYNCERR_OUTOFMEMORY;
    }

    // check if SYNCTEX or compressed SYNCTEX file is present
    TempStr texGzFile = str::JoinTemp(basePath, StrL(".synctex.gz"));
    TempStr texFile = str::JoinTemp(basePath, StrL(".synctex"));

    if (file::Exists(texGzFile) || file::Exists(texFile)) {
        // due to a bug with synctex_parser.c, this must always be
        // the pdffilename to the .synctex file (even if a .synctex.gz file is used instead)
        *sync = new SyncTex(texFile, pdffilename, engine);
        return *sync ? PDFSYNCERR_SUCCESS : PDFSYNCERR_OUTOFMEMORY;
    }

    return PDFSYNCERR_SYNCFILE_NOTFOUND;
}

// PDFSYNC synchronizer

// Read one line and skip its NUL terminators, including blank lines.
static Str ReadSyncLine(Str& rest) {
    if (len(rest) == 0) {
        return {};
    }
    Str line;
    str::CutChar(rest, 0, &line, &rest);
    str::TrimChar(rest, 0);
    return line;
}

// see http://itexmac.sourceforge.net/pdfsync.html for the specification
int Pdfsync::RebuildIndexIfNeeded() {
    if (!NeedsToRebuildIndex()) {
        return PDFSYNCERR_SUCCESS;
    }

    Str data = file::ReadFile(syncFilePath);
    AutoFree freeData(data.s);
    if (len(data) == 0) {
        return PDFSYNCERR_SYNCFILE_CANNOT_BE_OPENED;
    }

    // convert the file data into a list of zero-terminated strings
    str::TransCharsInPlace(data, StrL("\r\n"), StrL("\0\0"));

    // parse preamble (jobname and version marker)
    // replace star by spaces (TeX uses stars instead of spaces in filenames)
    str::TransCharsInPlace(data, StrL("*/"), StrL(" \\"));
    Str rest = data;
    TempStr jobName = strconv::AnsiToUtf8Temp(ReadSyncLine(rest));
    jobName = str::JoinTemp(jobName, StrL(".tex"));
    jobName = PrependDirTemp(jobName);

    Str version = ReadSyncLine(rest);
    UINT versionNumber = 0;
    if (str::IsNull(version) || str::IsNull(str::Parse(version, "version %u", &versionNumber)) || versionNumber != 1) {
        return PDFSYNCERR_SYNCFILE_CANNOT_BE_OPENED;
    }

    // reset synchronizer database
    srcfiles.Reset();
    VecReset(lines);
    VecReset(points);
    VecReset(fileIndex);
    VecReset(sheetIndex);

    Vec<int> filestack;
    int page = 1;
    int maxPageNo = engine->PageCount();
    // indexed by sheet number; -1 for a sheet the file doesn't describe
    for (int i = 0; i <= maxPageNo; i++) {
        VecAppend(sheetIndex, -1);
    }

    // add the initial tex file to the source file stack
    VecAppend(filestack, len(srcfiles));
    srcfiles.Append(jobName);
    VecAppend(fileIndex, {});

    // parse data
    while (Str line = ReadSyncLine(rest)) {
        switch (line.s[0]) {
            case 'l': {
                PdfsyncLine psline{.file = VecLast(filestack)};
                Str column = str::Parse(line, "l %u %u", &psline.record, &psline.line);
                if (!str::IsNull(column)) {
                    str::Parse(column, " %u", &psline.column);
                    VecAppend(lines, psline);
                }
            } break;

            case 's': {
                uint sheet = 0;
                if (str::IsNull(str::Parse(line, "s %u", &sheet))) {
                    break;
                }
                // page 0 skips the 'p' records of a sheet that isn't in the document
                page = (sheet >= 1 && sheet <= (uint)maxPageNo) ? (int)sheet : 0;
                if (page > 0) {
                    sheetIndex[page] = len(points);
                }
            } break;

            case 'p': {
                if (0 == page || page > maxPageNo) {
                    break;
                }
                PdfsyncPoint pspoint{.page = (UINT)page};
                if (!str::IsNull(str::Parse(line, "p%?* %u %u %u", &pspoint.record, &pspoint.x, &pspoint.y))) {
                    VecAppend(points, pspoint);
                }
            } break;

            case '(': {
                TempStr filename = strconv::AnsiToUtf8Temp(Str(line.s + 1, line.len - 1));
                if (len(filename) >= 2 && filename.s[0] == '"' && filename.s[len(filename) - 1] == '"') {
                    filename = str::DupTemp(Str(filename.s + 1, len(filename) - 2));
                }
                // undecorate the filepath: replace * by space and / by \ (backslash)
                str::TransCharsInPlace(filename, StrL("*/"), StrL(" \\"));
                // if the file name extension is not specified then add the suffix '.tex'
                if (len(path::GetExtTemp(filename)) == 0) {
                    filename = str::JoinTemp(filename, StrL(".tex"));
                }
                // ensure that the path is absolute
                if (!path::IsAbsolute(filename)) {
                    filename = PrependDirTemp(filename);
                }

                VecAppend(filestack, len(srcfiles));
                srcfiles.Append(filename);
                VecAppend(fileIndex, {len(lines), len(lines)});
            } break;

            case ')':
                if (len(filestack) > 1) {
                    fileIndex[VecPop(filestack)].end = len(lines);
                }
                break;
        }
    }

    fileIndex[0].end = len(lines);
    ReportIf(len(filestack) != 1);

    return MarkIndexWasRebuilt();
}

// convert a coordinate from the sync file into a PDF coordinate
constexpr double kSyncToPdfCoordinateDiv = 65781.76;

static int cmpLineRecords(const void* a, const void* b) {
    return (int)((PdfsyncLine*)a)->record - (int)((PdfsyncLine*)b)->record;
}

// If `srcfilepath` doesn't exist on disk, checks whether it's been moved to sit
// next to the PDF document (which happens if all files are moved together)
static void TryRecoverMovedSourceFile(Str& srcfilepath, Str pdfPath) {
    if (file::Exists(srcfilepath)) {
        return;
    }
    TempStr altsrcpath = path::GetDirTemp(pdfPath);
    altsrcpath = path::JoinTemp(altsrcpath, path::GetBaseNameTemp(srcfilepath));
    if (!str::Eq(altsrcpath, srcfilepath) && file::Exists(altsrcpath)) {
        str::ReplaceWithCopy(&srcfilepath, altsrcpath);
    }
}

int Pdfsync::DocToSource(int pageNo, Point pt, Str& filename, int* line, int* col) {
    int res = RebuildIndexIfNeeded();
    if (res != PDFSYNCERR_SUCCESS) {
        return res;
    }

    // find the entry in the index corresponding to this page
    int nPages = engine->PageCount();
    if (pageNo < 1 || pageNo >= len(sheetIndex) || pageNo > nPages || sheetIndex[pageNo] < 0) {
        return PDFSYNCERR_INVALID_PAGE_NUMBER;
    }

    // PdfSync coordinates are y-inversed
    Rect mbox = engine->PageMediabox(pageNo).Round();
    pt.y = mbox.dy - pt.y;

    // distance to the closest pdf location (in the range <kPdfsyncEpsilonSquare)
    UINT closest_xydist = UINT_MAX;
    UINT selected_record = UINT_MAX;
    // Without a nearby point, use the closest vertical match.
    UINT closest_ydist = UINT_MAX;        // vertical distance between the hit point and the vertically-closest record
    UINT closest_xdist = UINT_MAX;        // horizontal distance between the hit point and the vertically-closest record
    UINT closest_ydist_record = UINT_MAX; // vertically-closest record

    // read all the sections of 'p' declarations for this pdf sheet
    for (int i = sheetIndex[pageNo]; i < len(points) && points[i].page == (uint)pageNo; i++) {
        // check whether it is closer than the closest point found so far
        UINT dx = abs(pt.x - (int)(points[i].x / kSyncToPdfCoordinateDiv));
        UINT dy = abs(pt.y - (int)(points[i].y / kSyncToPdfCoordinateDiv));
        UINT dist = (dx * dx) + (dy * dy);
        if (dist < kPdfsyncEpsilonSquare && dist < closest_xydist) {
            selected_record = points[i].record;
            closest_xydist = dist;
        } else if ((closest_xydist == UINT_MAX) && dy < kPdfsyncEpsilonY &&
                   (dy < closest_ydist || (dy == closest_ydist && dx < closest_xdist))) {
            closest_ydist_record = points[i].record;
            closest_ydist = dy;
            closest_xdist = dx;
        }
    }

    if (selected_record == UINT_MAX) {
        selected_record = closest_ydist_record;
    }
    if (selected_record == UINT_MAX) {
        return PDFSYNCERR_NO_SYNC_AT_LOCATION; // no record was found close enough to the hit point
    }

    // We have a record number, we need to find its declaration ('l ...') in the syncfile
    PdfsyncLine cmp;
    cmp.record = selected_record;
    PdfsyncLine* found = (PdfsyncLine*)bsearch(&cmp, VecData(lines), len(lines), sizeof(PdfsyncLine), cmpLineRecords);
    ReportIf(!found);
    if (!found) {
        return PDFSYNCERR_NO_SYNC_AT_LOCATION;
    }

    Str path = srcfiles[found->file];
    str::ReplaceWithCopy(&filename, path::NormalizeTemp(path));
    TryRecoverMovedSourceFile(filename, pdfPath);

    *line = (int)found->line;
    *col = (int)found->column;
    *col = std::max(*col, 0);

    return PDFSYNCERR_SUCCESS;
}

// Collect consecutive records for the requested line, or the nearest line within kEpsilonLine.
// Column is ignored.
UINT Pdfsync::SourceToRecord(Str srcfilename, int line, int /*col*/, Vec<int>& records) {
    if (len(srcfilename) == 0) {
        return PDFSYNCERR_INVALID_ARGUMENT;
    }

    // convert the source file to an absolute path
    TempStr srcfilepath = path::IsAbsolute(srcfilename) ? srcfilename : PrependDirTemp(srcfilename);
    if (len(srcfilepath) == 0) {
        return PDFSYNCERR_OUTOFMEMORY;
    }

    // find the source file entry
    int isrc;
    for (isrc = 0; isrc < len(srcfiles); isrc++) {
        Str path = srcfiles[isrc];
        if (path::IsSame(srcfilepath, path)) {
            break;
        }
    }
    if (isrc == len(srcfiles)) {
        return PDFSYNCERR_UNKNOWN_SOURCEFILE;
    }

    if (fileIndex[isrc].start == fileIndex[isrc].end) {
        return PDFSYNCERR_NORECORD_IN_SOURCEFILE; // there is not any record declaration for that particular source file
    }

    // look for sections belonging to the specified file
    // starting with the first section that is declared within the scope of the file.
    UINT min_distance = kEpsilonLine; // distance to the closest record
    int lineIx = -1;                  // closest record-line index

    for (int isec = fileIndex[isrc].start; isec < fileIndex[isrc].end; isec++) {
        // does this section belong to the desired file?
        if (lines[isec].file != isrc) {
            continue;
        }

        UINT d = abs((int)lines[isec].line - line);
        if (d < min_distance) {
            min_distance = d;
            lineIx = isec;
            if (0 == d) {
                break; // We have found a record for the requested line!
            }
        }
    }
    if (lineIx < 0) {
        return PDFSYNCERR_NORECORD_FOR_THATLINE;
    }

    // we read all the consecutive records until we reach a record belonging to another line
    for (int i = lineIx; i < len(lines) && lines[i].line == lines[lineIx].line; i++) {
        VecAppend(records, (int)lines[i].record);
    }

    return PDFSYNCERR_SUCCESS;
}

int Pdfsync::SourceToDoc(Str srcfilename, int line, int col, int* page, Vec<Rect>& rects) {
    int res = RebuildIndexIfNeeded();
    if (res != PDFSYNCERR_SUCCESS) {
        return res;
    }

    Vec<int> found_records;
    UINT ret = SourceToRecord(srcfilename, line, col, found_records);
    if (ret != PDFSYNCERR_SUCCESS || len(found_records) == 0) {
        return (int)ret;
    }

    VecReset(rects);

    // records have been found for the desired source position:
    // we now find the page and positions in the PDF corresponding to these found records
    int firstPage = 0;
    for (PdfsyncPoint& p : points) {
        if (!VecContains(found_records, (int)p.record)) {
            continue;
        }
        if (firstPage != 0 && firstPage != (int)p.page) {
            continue;
        }
        firstPage = *page = (int)p.page;
        RectF rc((float)(p.x / kSyncToPdfCoordinateDiv), (float)(p.y / kSyncToPdfCoordinateDiv), kMarkSize, kMarkSize);
        // PdfSync coordinates are y-inversed
        RectF mbox = engine->PageMediabox(firstPage);
        rc.y = mbox.dy - (rc.y + rc.dy);
        VecAppend(rects, rc.Round());
    }

    if (len(rects) > 0) {
        return PDFSYNCERR_SUCCESS;
    }
    // the record does not correspond to any point in the PDF: this is possible...
    return PDFSYNCERR_NOSYNCPOINT_FOR_LINERECORD;
}

#if !OS_WASM
static bool PathHasNonAscii(Str s) {
    if (len(s) == 0) {
        return false;
    }
    for (int i = 0; i < s.len; i++) {
        if ((u8)s.s[i] > 127) {
            return true;
        }
    }
    return false;
}

static Str ConvertLocalToUTF8(Str localStr) {
    if (len(localStr) == 0) {
        return {};
    }
#if !OS_WIN
    return str::Dup(localStr);
#else
    UINT acp = GetACP();
    int wLen = MultiByteToWideChar(acp, MB_ERR_INVALID_CHARS, localStr.s, -1, nullptr, 0);
    if (wLen == 0) {
        return {};
    }
    WCHAR* wBuf = AllocArrayTemp<WCHAR>(wLen);
    if (!wBuf) {
        return {};
    }
    if (MultiByteToWideChar(acp, MB_ERR_INVALID_CHARS, localStr.s, -1, wBuf, wLen) == 0) {
        return {};
    }
    return strconv::WStrToUtf8(WStr(wBuf, wLen - 1));
#endif
}
#endif

// The temp files WriteTempSyncFile() wrote. A synctex scanner reads its file
// for as long as it lives, so they can only go once, on the way out.
static StrNode* gSyncTempFiles;

void DeleteSyncTempFiles() {
    for (StrNode* node = gSyncTempFiles; node; node = node->next) {
        file::Delete(node->s);
        file::Delete(path::GetPathNoExtTemp(node->s));
    }
    FreeStrNode(nullptr, gSyncTempFiles);
    gSyncTempFiles = nullptr;
}

#if !OS_WASM
// Keep the OS-created file to reserve the name until the scanner is done.
// Renaming it would let another viewer reuse it and replace our live index.
static TempStr WriteTempSyncFile(Str data, Str who) {
    TempStr tempPath = GetTempFilePathTemp(StrL("stx")); // stxabcdef.tmp
    if (len(tempPath) == 0) {
        logf("%s: unable to get temp file path. error: %d.\n", who, errno);
        return {};
    }
    TempStr tempPathSync = str::JoinTemp(tempPath, StrL(".synctex"));
    StrNode* node = AllocStrNode(nullptr, tempPathSync);
    if (!node || !file::WriteFile(tempPathSync, data)) {
        logf("%s: unable to create temp index '%s'.\n", who, tempPathSync);
        file::Delete(tempPathSync);
        file::Delete(tempPath);
        FreeStrNode(nullptr, node);
        return {};
    }
    node->next = gSyncTempFiles;
    gSyncTempFiles = node;
    return tempPathSync;
}

static TempStr PrepareSyncFile(TempStr pathSync) {
    if (len(pathSync) == 0) {
        return {};
    }
    Str src = file::ReadFile(pathSync);
    AutoFree freeSrc(src.s);
    if (len(src) == 0) {
        logf("PrepareSyncFile: '%s' failed\n", pathSync);
        return {};
    }
#if OS_WIN
    bool isUtf8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src.s, -1, nullptr, 0) != 0;
#else
    const u8* scan = (const u8*)src.s;
    bool isUtf8 = isLegalUTF8String(&scan, scan + len(src));
#endif
    if (isUtf8) {
        logf("PrepareSyncFile: '%s' is utf-8 (created by lualatex)\n", pathSync);
        // SyncTeX's narrow file API needs an ASCII path.
        if (!PathHasNonAscii(pathSync)) {
            return pathSync;
        }
    }
    Str converted = isUtf8 ? Str{} : ConvertLocalToUTF8(src);
    AutoFree freeConverted(converted.s);
    if (!isUtf8 && len(converted) == 0) {
        logf("PrepareSyncFile: unable to convert '%s' from local ansi to utf-8.\n", pathSync);
        return {};
    }
    TempStr tempPathSync = WriteTempSyncFile(isUtf8 ? src : converted, StrL("PrepareSyncFile"));
    if (len(tempPathSync) == 0) {
        return {};
    }
    logf("PrepareSyncFile: copied '%s' to '%s'\n", pathSync, tempPathSync);
    return tempPathSync;
}

static bool IsGzipFile(Str path) {
    // gzip files start with magic bytes 0x1f 0x8b; only need to read the header
    u8 buf[2] = {0};
    int nRead = file::ReadN(path, buf, sizeof(buf));
    return nRead == 2 && buf[0] == 0x1f && buf[1] == 0x8b;
}

// returns path of ungzipped file
static TempStr ungzipToTempSync(Str gzPath) {
    if (len(gzPath) == 0) {
        return {};
    }
    Str compr = file::ReadFile(gzPath);
    if (len(compr) == 0) {
        logf("ungzipToTempSync: file::ReadFile() '%s' failed\n", gzPath);
        return {};
    }
    logf("ungzipToTempSync: file::ReadFile() did read '%s'\n", gzPath);
    constexpr int kMaxSyncTexSize = 256 * 1024 * 1024;
    int expansionLimit = (int)std::min((i64)kMaxSyncTexSize, (i64)len(compr) * 1000);
    Str uncompr = Ungzip(compr, expansionLimit);
    str::Free(compr);
    if (len(uncompr) == 0) {
        return {};
    }

    TempStr tempPathSync = WriteTempSyncFile(uncompr, StrL("ungzipToTempSync"));
    str::Free(uncompr);
    if (len(tempPathSync) == 0) {
        return {};
    }

    logf("ungzipToTempSync: ungzip '%s' to '%s'\n", gzPath, tempPathSync);
    return tempPathSync;
}

// SYNCTEX synchronizer
int SyncTex::RebuildIndexIfNeeded() {
    if (!NeedsToRebuildIndex()) {
        logf("SyncTex::RebuildIndexIfNeeded: no need to rebuild\n");
        return PDFSYNCERR_SUCCESS;
    }
    synctex_scanner_free(scanner);
    scanner = nullptr;
    TempStr pathSync = syncFilePath;
    TempStr pathSyncGz = str::JoinTemp(path::GetPathNoExtTemp(pathSync), StrL(".synctex.gz"));
    TempStr plainSync = pathSync;
    if (file::Exists(pathSync)) {
        if (IsGzipFile(pathSync)) {
            // --synctex=NUMBER with NUMBER&2 stores gzip in a .synctex file.
            plainSync = ungzipToTempSync(pathSync);
        }
    } else if (file::Exists(pathSyncGz)) {
        plainSync = ungzipToTempSync(pathSyncGz);
    } else {
        return PDFSYNCERR_SYNCFILE_NOTFOUND;
    }
    TempStr readyPath = PrepareSyncFile(plainSync);
    if (len(readyPath) == 0) {
        logf("SyncTex::RebuildIndexIfNeeded: temp file for origin file '%s' not found\n", pathSync);
        return PDFSYNCERR_SYNCFILE_NOTFOUND;
    }
    i64 fsize = file::GetSize(readyPath);
    logf("SyncTex::RebuildIndexIfNeeded: org path: %s\n; final file path: %s, final file size: %lld.\n", pathSync,
         readyPath, fsize);

    scanner = synctex_scanner_new_with_output_file(CStrTemp(readyPath), nullptr, 1);
    if (scanner) {
        logf("SyncTex::RebuildIndexIfNeeded: file '%s' is ok.\n", pathSync);
    } else {
        return PDFSYNCERR_SYNCFILE_NOTFOUND;
    }
    return MarkIndexWasRebuilt();
}

// Use Unix rules for WSL mount paths, or non-UNC sources when the sync file is on a WSL share.
static bool IsUnixSourcePath(Str syncFilePath, Str resolvedSrcPath) {
    if (len(syncFilePath) == 0 || len(resolvedSrcPath) == 0) {
        return false;
    }

    if (path::IsWslUnc(syncFilePath) && !path::IsWslUnc(resolvedSrcPath)) {
        return true;
    }

    return path::IsWslMount(resolvedSrcPath);
}

int SyncTex::DocToSource(int pageNo, Point pt, Str& filename, int* line, int* col) {
    logf("SyncTex::DocToSource: '%s', pageNo: %d\n", syncFilePath, pageNo);
    int res = RebuildIndexIfNeeded();
    if (res != PDFSYNCERR_SUCCESS) {
        ReportDebugIf(true);
        return res;
    }
    if (!scanner) {
        ReportIf(true);
        return PDFSYNCERR_SYNCFILE_NOTFOUND;
    }

    // Coverity: at this point, this->scanner->flags.has_parsed == 1 and thus
    // synctex_scanner_parse never gets the chance to freeing the scanner
    if (synctex_edit_query(scanner, pageNo, (float)pt.x, (float)pt.y) <= 0) {
        return PDFSYNCERR_NO_SYNC_AT_LOCATION;
    }

    synctex_node_p node = synctex_scanner_next_result(this->scanner);
    if (!node) {
        return PDFSYNCERR_NO_SYNC_AT_LOCATION;
    }

    Str name = Str(synctex_scanner_get_name(this->scanner, synctex_node_tag(node)));
    if (len(name) == 0) {
        return PDFSYNCERR_UNKNOWN_SOURCEFILE;
    }

    // Reject source names that can inject editor arguments (GHSA-jf4v-rw66-j4w2).
    // SyncTeX uses legitimate asterisks to encode spaces.
    if (str::ContainsCharAny(name, StrL("\"<>|\r\n\t"))) {
        logf("SyncTex::DocToSource: rejecting source name with an illegal char: '%s'\n", name);
        return PDFSYNCERR_UNKNOWN_SOURCEFILE;
    }

    str::ReplaceWithCopy(&filename, name);
    if (len(filename) == 0) {
        return PDFSYNCERR_OUTOFMEMORY;
    }

    // Unescape SyncTeX's space encoding: * represents a space in filenames
    str::TransCharsInPlace(filename, StrL("*"), StrL(" "));

    if (IsUnixSourcePath(syncFilePath, filename)) {
        // Treat filename as unix path

        // Resolve relative Unix paths relative to the sync file's directory
        if (filename.s[0] != '/') {
            TempStr unixSyncFilePath = path::WslUncToUnixTemp(syncFilePath);
            TempStr dir = path::GetDirTemp(unixSyncFilePath);
            Str joined = path::Join(dir, filename);
            str::Free(filename);
            filename = joined;
        }
    } else {
        // Treat filename as Windows path

        str::TransCharsInPlace(filename, StrL("/"), StrL("\\"));
        // Convert the source filepath to an absolute path
        if (!path::IsAbsolute(filename)) {
            Str abs = PrependDir(filename);
            str::Free(filename);
            filename = abs;
        }
        str::ReplaceWithCopy(&filename, path::NormalizeTemp(filename));
        TryRecoverMovedSourceFile(filename, pdfPath);
    }

    *line = synctex_node_line(node);
    *col = synctex_node_column(node);
    *col = std::max(*col, 0);

    return PDFSYNCERR_SUCCESS;
}

static const char* FindSyncTexInput(synctex_scanner_p scanner, Str pathName) {
    int tag = synctex_scanner_get_tag(scanner, CStrTemp(pathName));
    if (!tag) {
        TempStr variants[] = {path::WslUncToUnixTemp(pathName), path::WindowsToWslMountTemp(pathName)};
        for (TempStr variant : variants) {
            if (variant && (tag = synctex_scanner_get_tag(scanner, CStrTemp(variant)))) {
                break;
            }
        }
    }
    return tag ? synctex_scanner_get_name(scanner, tag) : nullptr;
}

struct SyncTexHit {
    int page;
    RectF box;
    float baseline;
    bool trailingSpace;
};

// Blank lines and comments may have no SyncTeX record. Keep the search local
// to the disputed line, and stop at the first mapped line in each direction.
static int NearbySyncTexPage(synctex_scanner_p scanner, int tag, int line, int step) {
    constexpr int kMaxNeighborDistance = 5;
    const char* name = synctex_scanner_get_name(scanner, tag);
    if (!name) {
        return 0;
    }
    for (int i = 0; i < kMaxNeighborDistance; i++) {
        if ((step < 0 && line <= 1) || (step > 0 && line == INT_MAX)) {
            break;
        }
        line += step;
        if (synctex_display_query(scanner, name, line, 0, 0) <= 0) {
            continue;
        }
        int page = 0;
        while (auto node = synctex_scanner_next_result(scanner)) {
            // The parser can substitute a different line, even on the opposite side.
            if (synctex_node_tag(node) != tag || synctex_node_line(node) != line) {
                continue;
            }
            int found = synctex_node_page(node);
            if (page && found != page) {
                return 0;
            }
            page = found;
        }
        if (page) {
            return page;
        }
    }
    return 0;
}

static int SelectSyncTexPage(synctex_scanner_p scanner, const Vec<SyncTexHit>& hits, int tag, int line) {
    Vec<int> bodyPages;
    for (const SyncTexHit& hit : hits) {
        if (hit.trailingSpace || hit.box.IsEmpty() || VecContains(bodyPages, hit.page)) {
            continue;
        }
        auto sheet = synctex_sheet_content(scanner, hit.page);
        if (sheet && (synctex_node_tag(sheet) != tag || synctex_node_line(sheet) != line)) {
            VecAppend(bodyPages, hit.page);
        }
    }
    // The output routine labels headers and footers with the line active at
    // shipout. Their inverse mapping can agree even when the text is on the next page.
    if (len(bodyPages) == 1) {
        return bodyPages[0];
    }
    Vec<int> matches;
    for (const SyncTexHit& hit : hits) {
        if (hit.box.IsEmpty() || VecContains(matches, hit.page)) {
            continue;
        }
        // At the edge of a text box, a glue node can point to the next paragraph.
        float x = hit.box.x + hit.box.dx / 2;
        if (synctex_edit_query(scanner, hit.page, x, hit.baseline) <= 0) {
            continue;
        }
        auto node = synctex_scanner_next_result(scanner);
        if (node && synctex_node_tag(node) == tag && synctex_node_line(node) == line) {
            VecAppend(matches, hit.page);
        }
    }
    if (len(matches) == 1) {
        return matches[0];
    }
    // A running header can also round-trip. Prefer the page shared by
    // the nearest mapped lines on both sides if it independently matched above.
    if (len(matches) > 1) {
        int before = NearbySyncTexPage(scanner, tag, line, -1);
        if (VecContains(matches, before) && before == NearbySyncTexPage(scanner, tag, line, 1)) {
            return before;
        }
    }
    return hits[0].page;
}

// Front matter can be typeset on a different page from the line that declared it.
// Use literal words up to the first TeX expression, with a shorter phrase for
// addresses or footnotes broken across printed lines.
static bool FindTexDeclaration(EngineBase* engine, const TexSyncLine& src, int* page, Vec<Rect>& rects) {
    bool address = str::Eq(src.command, StrL("address")) || str::Eq(src.command, StrL("email"));
    bool section = str::Eq(src.command, StrL("section")) || str::Eq(src.command, StrL("subsection"));
    if (!address && !section && !str::Eq(src.command, StrL("thanks")) && !str::Eq(src.command, StrL("author")) &&
        !str::Eq(src.command, StrL("title"))) {
        return false;
    }
    Str phrase = src.arg;
    int prefix = 0, words = 0;
    for (int i = 0; i < len(phrase); i++) {
        char c = phrase.s[i];
        if (strchr("$\\{}~^_#&", c)) {
            phrase.len = i;
            break;
        }
        if (str::IsWs(c) && i && !str::IsWs(phrase.s[i - 1]) && ++words == 5) {
            prefix = i;
        }
    }
    if (section && len(phrase) != len(src.arg)) {
        return false;
    }
    phrase = TrimTex(phrase);
    if (len(phrase) < 4) {
        return false;
    }
    TextSearch search(engine);
    // Prefer the SyncTeX page. Addresses are often printed at the end; titles
    // and author names are also repeated in running headers after the title page.
    int candidates[] = {*page, address ? engine->PageCount() : 1, address ? 1 : engine->PageCount()};
    for (int i = 0; i < dimofi(candidates); i++) {
        int candidate = candidates[i];
        if (i > 0 && (section || candidate == *page)) {
            continue;
        }
        Vec<TextSel>* match = search.FindFirstOnPage(candidate, phrase);
        if (!match && prefix) {
            match = search.FindFirstOnPage(candidate, Str(phrase.s, prefix));
        }
        if (match && len(*match) && (*match)[0].pageNo == candidate) {
            if (section) {
                bool overlaps = false;
                for (Rect box : rects) {
                    overlaps |= !box.Intersect((*match)[0].rect).IsEmpty();
                }
                if (!overlaps) {
                    continue;
                }
            }
            *page = candidate;
            VecReset(rects);
            for (const TextSel& sel : *match) {
                if (sel.pageNo == candidate) {
                    VecAppend(rects, sel.rect);
                }
            }
            return true;
        }
    }
    return false;
}

static void KeepTexBodyEdge(Vec<Rect>& rects, int step) {
    Rect edge;
    for (Rect r : rects) {
        if (r.IsEmpty()) {
            continue;
        }
        if (edge.IsEmpty() || ((r.y - edge.y) + (r.dy - edge.dy) * 0.5f) * step < 0) {
            edge = r;
        }
    }
    if (edge.IsEmpty()) {
        return;
    }
    // A formula may have separate boxes for its number, subscripts and full
    // row. Prefer the widest box centred on the same row as the extreme hit.
    Rect row = edge;
    for (Rect r : rects) {
        float delta = std::abs((r.y - edge.y) + (r.dy - edge.dy) * 0.5f);
        if (r.dx > row.dx && delta < std::min(edge.dy, r.dy) * 0.5f) {
            row = r;
        }
    }
    VecReset(rects);
    VecAppend(rects, row);
}

// CJK prose often interleaves single ideographs with TeX math. Compare its
// printed characters in order, retaining sentence endings to distinguish a
// shorter exercise from a longer one with the same opening.
static bool IsTexAnchorChar(int c) {
    return (c >= 0x3400 && c <= 0x9fff) || c == 0x3002;
}

static void CollectTexProseRows(Vec<Rect>& rows, Rect* coords, const int* indices, const Vec<int>& needle, int edge) {
    int last = len(needle) - 1;
    int lastWord = last;
    while (lastWord > 0 && needle[lastWord] == 0x3002) {
        lastWord--;
    }
    // A terminal inline formula and its punctuation can wrap below the last words.
    Rect firstRow = coords[indices[0]], lastRow = coords[indices[lastWord]];
    for (int j = indices[0]; j <= indices[last]; j++) {
        Rect glyph = coords[j];
        int mid = glyph.y + glyph.dy / 2;
        if (glyph.IsEmpty() || (edge > 0 && mid >= firstRow.y + firstRow.dy) || (edge < 0 && mid < lastRow.y)) {
            continue;
        }
        if (len(rows)) {
            Rect& row = VecLast(rows);
            if (std::abs(row.y + row.dy / 2 - mid) < std::min(row.dy, glyph.dy) / 2) {
                row = row.Union(glyph);
                continue;
            }
        }
        VecAppend(rows, glyph);
    }
}

static void LocateTexProse(EngineBase* engine, const TexSyncLine& line, int edge, int* page, Vec<Rect>& rects) {
    bool bodyGroup = edge && line.arg && line.arg.s + len(line.arg) + 1 == line.text.s + len(line.text);
    if (line.skip || line.conditional ||
        (line.command && !bodyGroup && !str::Eq(line.command, StrL("text")) && !str::Eq(line.command, StrL("item")) &&
         !str::Eq(line.command, StrL("par")) && !str::Eq(line.command, StrL("eqref")) &&
         !str::Eq(line.command, StrL("textbf")))) {
        return;
    }
    Vec<int> needle;
    for (int byte = 0; byte < len(line.text);) {
        int c = Utf8CodepointNext(line.text, byte);
        if (IsTexAnchorChar(c)) {
            VecAppend(needle, c);
        }
    }
    constexpr int kMinProseChars = 8;
    if (len(needle) < kMinProseChars) {
        return;
    }
    int found = 0;
    Vec<Rect> rows;
    for (int p = std::max(1, *page - 1); p <= std::min(*page + 1, engine->PageCount()); p++) {
        int n = 0;
        Rect* coords = nullptr;
        Str text = engine->GetTextForPage(p, &n, &coords);
        Vec<int> chars;
        Vec<int> indices;
        for (int i = 0, byte = 0; coords && i < n && byte < len(text); i++) {
            int c = Utf8CodepointNext(text, byte);
            if (IsTexAnchorChar(c) && !coords[i].IsEmpty()) {
                VecAppend(chars, c);
                VecAppend(indices, i);
            }
        }
        for (int i = 0; i + len(needle) <= len(chars); i++) {
            if (chars[i] != needle[0] || memcmp(&chars[i], &needle[0], len(needle) * sizeof(int)) != 0) {
                continue;
            }
            if (found) {
                return;
            }
            found = p;
            CollectTexProseRows(rows, coords, &indices[i], needle, edge);
        }
    }
    if (!found || !len(rows)) {
        return;
    }
    if (!edge && found == *page && len(rects)) {
        bool supported = true;
        for (Rect box : rects) {
            bool onRow = false;
            for (Rect row : rows) {
                onRow |= !row.Intersect(box).IsEmpty() && box.y >= row.y - row.dy / 2 &&
                         box.y + box.dy <= row.y + row.dy + row.dy / 2;
            }
            supported &= onRow;
        }
        if (supported) {
            return;
        }
    }
    *page = found;
    rects = rows;
}

// A proof-ending symbol can be placed on the next visual line after its text.
static void IncludeProofEnd(EngineBase* engine, int page, Vec<Rect>& rects) {
    if (len(rects) != 1) {
        return;
    }
    Rect last = rects[0];
    int n = 0;
    Rect* coords = nullptr;
    Str text = engine->GetTextForPage(page, &n, &coords);
    Rect nearest;
    for (int i = 0, byte = 0; coords && i < n && byte < len(text); i++) {
        int c = Utf8CodepointNext(text, byte);
        if (c != 0x25a1 && c != 0x220e) {
            continue;
        }
        Rect glyph = coords[i];
        int mid = glyph.y + glyph.dy / 2;
        if (!glyph.IsEmpty() && mid >= last.y && mid <= last.y + 3 * last.dy &&
            (nearest.IsEmpty() || glyph.y < nearest.y)) {
            nearest = glyph;
        }
    }
    if (!nearest.IsEmpty()) {
        rects[0] = nearest;
    }
}

// Generated lists may tag their running header and footer with the source
// line that prints the list. Start at the first box after the preceding text.
static void FindListStart(synctex_scanner_p scanner, const char* input, int prior, int page, Vec<Rect>& rects) {
    if (synctex_display_query(scanner, input, prior, 0, 0) <= 0) {
        return;
    }
    float bottom = 0;
    while (auto node = synctex_scanner_next_result(scanner)) {
        if (synctex_node_page(node) != page) {
            return;
        }
        bottom = std::max(bottom, synctex_node_box_visible_v(node));
    }
    Rect first;
    for (Rect r : rects) {
        if (!r.IsEmpty() && r.y >= bottom && (first.IsEmpty() || r.y < first.y)) {
            first = r;
        }
    }
    if (!first.IsEmpty()) {
        VecReset(rects);
        VecAppend(rects, first);
    }
}

int SyncTex::SourceToDoc(Str srcfilename, int line, int col, int* page, Vec<Rect>& rects) {
    logf("SyncTex::SourceToDoc: '%s', line: %d, col: %d\n", srcfilename, line, col);
    int res = RebuildIndexIfNeeded();
    if (res != PDFSYNCERR_SUCCESS) {
        return res;
    }
    if (!scanner) {
        ReportIf(true);
        return PDFSYNCERR_SYNCFILE_NOTFOUND;
    }

    TempStr srcfilepath = srcfilename;
    // convert the source file to an absolute path
    if (!path::IsAbsolute(srcfilename)) {
        srcfilepath = PrependDirTemp(srcfilename);
    }
    if (len(srcfilepath) == 0) {
        return PDFSYNCERR_OUTOFMEMORY;
    }

    // Resolve the editor's path through SyncTeX before reading it as TeX.
    const char* input = FindSyncTexInput(scanner, srcfilepath);
    if (!input) {
        return PDFSYNCERR_UNKNOWN_SOURCEFILE;
    }
    source.Load(srcfilepath);
    int originalLine = line;
    int edge = 0;
    if (line >= 1 && line <= len(source.lines)) {
        const auto& current = source.lines[line - 1];
        edge = current.skip && str::Eq(current.text, StrL("\\par")) ? -1 : current.boundary;
        if (current.inlineText) {
            edge = 0;
        }
        if (edge) {
            line = source.BodyLine(line, edge);
            if (line == originalLine) {
                edge = 0;
            }
        }
    }
    int ret = synctex_display_query(scanner, input, line, edge ? 0 : col, 0);
    bool indexTarget = false;
    if (ret <= 0 && line >= 1 && line <= len(source.lines) &&
        str::Eq(source.lines[line - 1].text, StrL("\\printindex"))) {
        // makeindex writes the displayed material to <jobname>.ind.
        TempStr indexPath = str::JoinTemp(path::GetPathNoExtTemp(pdfPath), StrL(".ind"));
        if (const char* index = FindSyncTexInput(scanner, indexPath)) {
            int indexLine = 1;
            if (edge < 0) {
                TexSyncSource generated;
                generated.Load(indexPath);
                int end = len(generated.lines);
                while (end && generated.lines[end - 1].skip) {
                    end--;
                }
                if (end) {
                    indexLine = generated.BodyLine(end, -1);
                } else {
                    indexLine = INT_MAX;
                }
            }
            ret = synctex_display_query(scanner, index, indexLine, 0, 0);
            indexTarget = ret > 0;
        }
    }
    if (ret <= 0 && line != originalLine) {
        line = originalLine;
        edge = 0;
        ret = synctex_display_query(scanner, input, line, col, 0);
    }
    if (ret <= 0) {
        return PDFSYNCERR_NOSYNCPOINT_FOR_LINERECORD;
    }

    // An inverse query invalidates the forward iterator. Keep the geometry
    // and the input-file tag independently of the scanner's result nodes.
    Vec<SyncTexHit> hits;
    bool multiplePages = false;
    int tag = 0;
    int mappedLine = 0;
    VecReset(rects);
    auto firstNode = synctex_scanner_next_result(scanner);
    if (!indexTarget && firstNode && line >= 2 && line <= len(source.lines) &&
        synctex_node_line(firstNode) < line - 1) {
        const auto& open = source.lines[line - 2];
        if (open.boundary == 1 && (str::Eq(open.arg, StrL("split")) || str::Eq(open.arg, StrL("aligned")))) {
            // amsmath records aligned rows together at the end of the environment.
            // When the first row resolves outside it, ask for that group explicitly.
            for (int i = line; i < len(source.lines); i++) {
                const auto& next = source.lines[i];
                if (!next.boundary) {
                    continue;
                }
                if (next.boundary == -1 && str::Eq(open.arg, next.arg)) {
                    if (synctex_display_query(scanner, input, i + 1, 0, 0) > 0) {
                        edge = 1;
                    } else {
                        synctex_display_query(scanner, input, line, col, 0);
                    }
                    firstNode = synctex_scanner_next_result(scanner);
                }
                break;
            }
        }
    }
    for (auto node = firstNode; node; node = synctex_scanner_next_result(scanner)) {
        int pageNo = synctex_node_page(node);
        if (pageNo < 1 || pageNo > engine->PageCount()) {
            continue;
        }
        if (len(hits) == 0) {
            tag = synctex_node_tag(node);
            // A display query can substitute a nearby recorded line for the requested one.
            mappedLine = synctex_node_line(node);
        } else if (pageNo != hits[0].page) {
            multiplePages = true;
        }
        RectF rc;
        rc.x = synctex_node_box_visible_h(node);
        rc.y = (float)((double)synctex_node_box_visible_v(node) - (double)synctex_node_box_visible_height(node));
        rc.dx = synctex_node_box_visible_width(node);
        rc.dy = (float)((double)synctex_node_box_visible_height(node) + (double)synctex_node_box_visible_depth(node));
        auto type = synctex_node_target_type(node);
        bool spacing = type == synctex_node_type_kern || type == synctex_node_type_glue;
        bool trailing = spacing && synctex_node_visible_h(node) >= rc.x + rc.dx - 0.5f;
        VecAppend(hits, {pageNo, rc, synctex_node_visible_v(node), trailing});
    }
    if (len(hits) == 0) {
        return PDFSYNCERR_NOSYNCPOINT_FOR_LINERECORD;
    }
    *page = multiplePages ? SelectSyncTexPage(scanner, hits, tag, mappedLine) : hits[0].page;
    const TexSyncLine targetLine = line >= 1 && line <= len(source.lines) ? source.lines[line - 1] : TexSyncLine{};
    Vec<Rect> caption;
    bool hasInk = false;
    for (const auto& hit : hits) {
        hasInk |= hit.page == *page && !hit.box.IsEmpty();
    }
    for (const SyncTexHit& hit : hits) {
        if (hit.page != *page || (hasInk && hit.box.IsEmpty())) {
            continue;
        }
        Rect box = hit.box.Round();
        VecAppend(rects, box);
        if (str::Eq(targetLine.command, StrL("caption")) &&
            synctex_edit_query(scanner, *page, hit.box.x + hit.box.dx / 2, hit.box.y + hit.box.dy / 2) > 0) {
            auto node = synctex_scanner_next_result(scanner);
            if (node && synctex_node_tag(node) == tag && synctex_node_line(node) == line) {
                VecAppend(caption, box);
            }
        }
    }
    if (len(caption)) {
        rects = caption;
    }
    if (indexTarget) {
        KeepTexBodyEdge(rects, edge < 0 ? -1 : 1);
        return PDFSYNCERR_SUCCESS;
    }
    if (line >= 1 && line <= len(source.lines)) {
        const auto* target = &source.lines[line - 1];
        if (str::Eq(target->text, StrL("\\maketitle"))) {
            for (int i = line - 2; i >= 0; i--) {
                if (str::Eq(source.lines[i].command, StrL("title"))) {
                    target = &source.lines[i];
                    break;
                }
            }
        }
        FindTexDeclaration(engine, *target, page, rects);
        if (!edge && str::ContainsChar(target->text, '&')) {
            // The split/aligned environment may attach every visual row to its
            // closing line. The two boundary rows still have a known order.
            for (int step : {1, -1}) {
                int neighbor = line - 1 - step;
                if (neighbor >= 0 && neighbor < len(source.lines)) {
                    const auto& bound = source.lines[neighbor];
                    int other = line - 1 + step;
                    if (bound.boundary == step && other >= 0 && other < len(source.lines) &&
                        source.lines[other].boundary != -step &&
                        (str::Eq(bound.arg, StrL("split")) || str::Eq(bound.arg, StrL("aligned")))) {
                        edge = step;
                        break;
                    }
                }
            }
        }
        if (edge) {
            KeepTexBodyEdge(rects, edge);
            // A kern at the right edge of the preceding paragraph can be
            // attributed to the first item. Use the parser's highest-ranked
            // non-spacing hit if spacing is the only evidence for this row.
            Rect first;
            bool supported = false;
            for (const SyncTexHit& hit : hits) {
                if (hit.page != *page || hit.trailingSpace || hit.box.IsEmpty()) {
                    continue;
                }
                Rect box = hit.box.Round();
                if (first.IsEmpty()) {
                    first = box;
                }
                supported |= len(rects) && !rects[0].Intersect(box).IsEmpty();
            }
            if (!supported && !first.IsEmpty() && len(rects)) {
                rects[0] = first;
            }
            const auto& origin = source.lines[originalLine - 1];
            if (origin.boundary == -1 && str::Eq(origin.arg, StrL("proof"))) {
                IncludeProofEnd(engine, *page, rects);
            }
        } else if (str::Eq(target->command, StrL("printbibliography"))) {
            FindListStart(scanner, input, source.BodyLine(line, -1), *page, rects);
        }
        auto& origin = source.lines[originalLine - 1];
        if (edge > 0 && origin.heading) {
            // A named theorem can start mid-line, before its first sentence.
            TexSyncLine heading{origin.heading};
            heading.conditional = origin.conditional;
            LocateTexProse(engine, heading, 0, page, rects);
        } else {
            LocateTexProse(engine, *target, edge, page, rects);
        }
    }
    return PDFSYNCERR_SUCCESS;
}

#if IS_DEBUG
// the magnification and X offset SyncTeX parses for pdfPath, with LC_NUMERIC
// set to locale, and LC_NUMERIC after the parse (restored after that); false
// if the locale or the parse fails
static bool ParseSynctexInLocale(Str pdfPath, const char* locale, float* mag, int* xOffset, TempStr* localeAfter) {
    TempStr saved = str::DupTemp(Str(setlocale(LC_NUMERIC, nullptr)));
    if (!setlocale(LC_NUMERIC, locale)) {
        return false;
    }
    synctex_scanner_p scanner = synctex_scanner_new_with_output_file(CStrTemp(pdfPath), nullptr, 1);
    if (scanner) {
        *mag = synctex_scanner_magnification(scanner);
        *xOffset = synctex_scanner_x_offset(scanner);
        synctex_scanner_free(scanner);
    }
    *localeAfter = str::DupTemp(Str(setlocale(LC_NUMERIC, nullptr)));
    setlocale(LC_NUMERIC, CStrTemp(saved));
    return scanner != nullptr;
}

// SyncTeX parses its decimals ("Magnification:1.5", "X Offset:1.5in") the
// same in any locale and leaves the app's locale alone. It switched LC_NUMERIC
// to "C" around strtod() and back with a pointer into setlocale()'s buffer,
// which the switch had overwritten: the app was left in "C" (and, while
// switched, other threads parsed numbers in "C").
bool PdfSync_UnitTestNumberLocale() {
    TempStr pdfPath = str::JoinTemp(GetTempFilePathTemp(StrL("syn")), StrL(".pdf"));
    TempStr synctexPath = str::JoinTemp(path::GetPathNoExtTemp(pdfPath), StrL(".synctex"));
    Str synctex = StrL(
        "SyncTeX Version:1\nInput:1:test.tex\nOutput:pdf\nMagnification:1000\nUnit:1\nX Offset:0\nY Offset:0\n"
        "Content:\n{1\n(1,5:13569629,10238041:9965148,465734,140115\nx1,2:13860384,10238041\n)\n}1\n"
        "Postamble:\nCount:3\nPost scriptum:\nMagnification:1.5\nX Offset:1.5in\n");
    if (!file::WriteFile(synctexPath, synctex)) {
        return false;
    }
    float magC = 0, magDe = 0;
    int xC = 0, xDe = 0;
    TempStr after;
    bool ok = ParseSynctexInLocale(pdfPath, "C", &magC, &xC, &after) && xC != 0;
    // in a German locale too, where the system has one
    TempStr saved = str::DupTemp(Str(setlocale(LC_NUMERIC, nullptr)));
    bool hasDe = setlocale(LC_NUMERIC, "de-DE") != nullptr;
    setlocale(LC_NUMERIC, CStrTemp(saved));
    if (ok && hasDe) {
        bool okDe = ParseSynctexInLocale(pdfPath, "de-DE", &magDe, &xDe, &after);
        if (!okDe || magDe != magC || xDe != xC || !str::Eq(after, StrL("de-DE"))) {
            fprintf(stderr, "synctex in de-DE: magnification %g x offset %d (in C: %g %d), locale after: %s\n", magDe,
                    xDe, magC, xC, after.s ? after.s : "");
            ok = false;
        }
    }
    file::Delete(synctexPath);
    return ok;
}
#endif
#endif // !OS_WASM

#endif // OS_WASM
