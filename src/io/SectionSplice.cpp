#include "io/SectionSplice.h"

#include "core/Log.h"
#include "io/SectionRebuild.h"
#include "nfs/World.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <cstring>

namespace {

u64 AlignUp(u64 value, u64 to) { return (value + to - 1) / to * to; }

u32 Read32(const std::vector<u8>& bytes, size_t at) {
    u32 v = 0;
    if (at + 4 <= bytes.size()) std::memcpy(&v, bytes.data() + at, 4);
    return v;
}

// The end of the last chunk that is not zero-id padding.
size_t UsedLength(const std::vector<u8>& bytes) {
    size_t at = 0, used = 0;
    while (at + 8 <= bytes.size()) {
        const u32 id = Read32(bytes, at), size = Read32(bytes, at + 4);
        if (at + 8 + (size_t)size > bytes.size()) break;
        if (id != 0) used = at + 8 + size;
        at += 8 + (size_t)size;
    }
    return used;
}

// Makes the filler behind the last chunk one padding chunk that ends exactly
// where the section does. The game walks a section chunk by chunk to its very
// end: with plain zeros there it steps 8 bytes at a time, and when 4 are left
// over it takes the size of a chunk from whatever lies behind the section in
// memory -- now and then a crash as the section loads (0x43BD50).
void CloseSection(std::vector<u8>& bytes) {
    size_t at = 0;
    while (at + 8 <= bytes.size()) {
        const size_t next = at + 8 + (size_t)Read32(bytes, at + 4);
        if (next > bytes.size()) break;
        at = next;
    }
    if (at == bytes.size()) return;
    const size_t used = UsedLength(bytes);
    if (bytes.size() - used < 8) bytes.resize((size_t)AlignUp(used + 8, 16), 0);
    std::fill(bytes.begin() + (std::ptrdiff_t)used, bytes.end(), (u8)0);
    const u32 size = (u32)(bytes.size() - used - 8);
    std::memcpy(bytes.data() + used + 4, &size, 4);
}

} // namespace

std::vector<u8> SpliceSection(ByteSpan section, std::vector<ChunkEdit> edits) {
    std::sort(edits.begin(), edits.end(),
              [](const ChunkEdit& a, const ChunkEdit& b) { return a.start < b.start; });

    std::vector<u8> out;
    out.reserve(section.size + 65536);
    size_t cursor = 0;

    for (ChunkEdit& edit : edits) {
        // Padding the last save left behind belongs to the chunk it followed.
        size_t end = edit.end;
        while (end + 8 <= section.size && section.read<u32>(end) == 0) {
            const u32 size = section.read<u32>(end + 4);
            if (end + 8 + (size_t)size > section.size) break;
            end += 8 + (size_t)size;
        }

        out.insert(out.end(), section.data + cursor, section.data + edit.start);
        out.insert(out.end(), edit.bytes.begin(), edit.bytes.end());

        const long long delta = (long long)edit.bytes.size() - (long long)(end - edit.start);
        size_t pad = (size_t)(((-delta) % 128 + 128) % 128);
        if (pad != 0 && pad < 8) pad += 128;
        if (pad) {
            const size_t at = out.size();
            out.resize(at + pad, 0);
            const u32 size = (u32)(pad - 8);
            std::memcpy(out.data() + at + 4, &size, 4);
        }
        cursor = end;
    }
    out.insert(out.end(), section.data + cursor, section.data + section.size);

    // The zeros after the last chunk are only filler to the section's length,
    // so they give way to growth before the section itself grows.
    if (out.size() > section.size)
        out.resize(std::max(UsedLength(out), section.size), 0);
    if (out.size() < section.size) out.resize(section.size, 0);
    out.resize((size_t)AlignUp(out.size(), 16), 0);
    CloseSection(out);
    return out;
}

void PlanSectionSpans(const nfs::World& world, const nfs::Section& section,
                      std::vector<u8> bytes, const std::vector<SpanOverlayInfo>& existing,
                      const std::string& label, SectionSpanPlan& out) {
    const ByteSpan stream = world.StreamBytes();

    // Whether [at, at + size) is free: inside the stream it may not cross the
    // stream's end, and it may not overlap another section where the table now
    // puts it, nor any span but this section's own. Every range is tested
    // whole -- a span that starts before `at` and runs into it counts too
    // (missing that let a grown Q35 and a Q36 sent home share bytes, and the
    // game crashed reading Q36).
    const auto isFree = [&](u64 at, u64 size) {
        const u64 end = at + size;
        if (at < stream.size && end > stream.size) return false;
        for (const nfs::Section& other : world.Table().Sections()) {
            if (other.tableEntryOffset == section.tableEntryOffset || other.streamSize == 0) continue;
            if (other.streamOffset < end && other.streamOffset + other.streamSize > at) return false;
        }
        for (const SpanOverlayInfo& span : existing) {
            if (span.layoutFile || span.fileOffset == section.streamOffset) continue;
            if (span.fileOffset < end && span.fileOffset + span.byteCount > at) return false;
        }
        return true;
    };
    u64 highestEnd = stream.size;
    for (const nfs::Section& other : world.Table().Sections())
        highestEnd = std::max<u64>(highestEnd, other.streamOffset + other.streamSize);
    for (const SpanOverlayInfo& span : existing)
        if (!span.layoutFile) highestEnd = std::max<u64>(highestEnd, span.fileOffset + span.byteCount);

    // Home first -- where the game shipped it -- then wherever an earlier
    // edit moved it, then somewhere new past the end of everything.
    u64 offset;
    if (isFree(section.originalStreamOffset, bytes.size()))
        offset = section.originalStreamOffset;
    else if (section.streamOffset >= stream.size && isFree(section.streamOffset, bytes.size()))
        offset = section.streamOffset;
    else
        offset = AlignUp(highestEnd + 4096, 2048);

    const u32 size = (u32)bytes.size();
    const u32 geometry = SectionGeometrySize(bytes);

    for (const SpanOverlayInfo& span : existing) {
        const bool sameSection =
            span.layoutFile
                ? span.fileOffset < section.tableEntryOffset + 80 &&
                  span.fileOffset + span.byteCount > section.tableEntryOffset
                : span.fileOffset == section.streamOffset;
        if (sameSection &&
            std::find(out.superseded.begin(), out.superseded.end(), span.path) == out.superseded.end())
            out.superseded.push_back(span.path);
    }

    const std::wstring region = world.Region();
    // One the editor brought in is named by its number (its letters are not
    // all ones a file name can hold), and its table entry is made from the
    // span file itself whenever the region file is written.
    // (A map mod's own past Z are named so too, and have an entry like any other.)
    const bool brought = world.Brought(section.number);
    const std::wstring name = section.number >= 2700 ? std::to_wstring(section.number)
                                      : std::wstring(section.name.begin(), section.name.end());

    SectionSpan body;
    body.name = label + " (section " + section.name + ")";
    body.key = region + L"-" + name + L"-stream";
    body.fileOffset = offset;
    body.bytes = std::move(bytes);
    out.spans.push_back(std::move(body));

    out.tableChanged = offset != section.originalStreamOffset ||
                       size != section.originalStreamSize ||
                       geometry != section.originalOtherSize;
    if (out.tableChanged && !brought) {
        SectionSpan table;
        table.name = "section " + section.name + " in the region table";
        table.key = region + L"-" + name + L"-table";
        table.fileOffset = section.tableEntryOffset + 0x14;
        table.layoutFile = true;
        table.bytes.resize(12);
        const u32 offset32 = (u32)offset;
        std::memcpy(table.bytes.data(), &offset32, 4);
        std::memcpy(table.bytes.data() + 4, &size, 4);
        std::memcpy(table.bytes.data() + 8, &geometry, 4);
        out.spans.push_back(std::move(table));
    }

    out.offset = offset;
    out.size = size;
    out.moved = offset != section.streamOffset;
}

size_t RepairOverlappingSpans(const nfs::World& world, const std::wstring& modelsFolder) {
    const std::wstring region = world.Region();
    std::vector<SpanOverlayInfo> spans;
    ListSpanOverlays(modelsFolder, region, spans);
    std::vector<SpanOverlayInfo> stream;
    for (const SpanOverlayInfo& s : spans)
        if (!s.layoutFile && s.byteCount) stream.push_back(s);
    std::sort(stream.begin(), stream.end(),
              [](const SpanOverlayInfo& a, const SpanOverlayInfo& b) { return a.fileOffset < b.fileOffset; });

    u64 highestEnd = world.StreamBytes().size;
    for (const nfs::Section& s : world.Table().Sections())
        highestEnd = std::max<u64>(highestEnd, s.streamOffset + s.streamSize);
    for (const SpanOverlayInfo& s : stream) highestEnd = std::max<u64>(highestEnd, s.fileOffset + s.byteCount);

    size_t moved = 0;
    u64 reach = 0;   // the end of the furthest span so far, in offset order
    for (const SpanOverlayInfo& span : stream) {
        if (span.fileOffset >= reach) {
            reach = span.fileOffset + span.byteCount;
            continue;
        }
        // Overlaps one before it: this one goes. Its section, by the name
        // its file carries (<REGION>-<NAME>-stream.frssection).
        const std::wstring file = span.path.substr(span.path.find_last_of(L"\\/") + 1);
        const std::wstring prefix = region + L"-", suffix = L"-stream.frssection";
        const nfs::Section* section = nullptr;
        if (file.size() > prefix.size() + suffix.size() && file.compare(0, prefix.size(), prefix) == 0) {
            const std::wstring name = file.substr(prefix.size(), file.size() - prefix.size() - suffix.size());
            section = world.Table().FindByName(std::string(name.begin(), name.end()));
        }
        if (!section) {
            LOG_WARN("spans: %S overlaps another span and names no section; left as it is", file.c_str());
            reach = std::max<u64>(reach, span.fileOffset + span.byteCount);
            continue;
        }
        std::vector<u8> whole;
        {
            FILE* in = nullptr;
            if (::_wfopen_s(&in, span.path.c_str(), L"rb") == 0 && in) {
                std::fseek(in, 0, SEEK_END);
                const long size = std::ftell(in);
                std::fseek(in, 0, SEEK_SET);
                if (size > 0) {
                    whole.resize((size_t)size);
                    if (std::fread(whole.data(), 1, whole.size(), in) != whole.size()) whole.clear();
                }
                std::fclose(in);
            }
        }
        if (whole.size() < sizeof(SpanOverlayHeader) + span.byteCount) {
            LOG_WARN("spans: could not read %S to move it", span.path.c_str());
            continue;
        }
        const std::vector<u8> bytes(whole.begin() + sizeof(SpanOverlayHeader),
                                    whole.begin() + (std::ptrdiff_t)(sizeof(SpanOverlayHeader) + span.byteCount));
        const u64 offset = AlignUp(highestEnd + 4096, 2048);
        const std::wstring stem = file.substr(0, file.size() - std::wstring(L".frssection").size());
        const std::wstring tableKey = prefix + std::wstring(section->name.begin(), section->name.end()) + L"-table";
        std::vector<u8> entry(12);
        const u32 offset32 = (u32)offset, size = (u32)bytes.size(), geometry = SectionGeometrySize(bytes);
        std::memcpy(entry.data(), &offset32, 4);
        std::memcpy(entry.data() + 4, &size, 4);
        std::memcpy(entry.data() + 8, &geometry, 4);
        // The bytes first, then the entry: should the entry fail, the section
        // is read where it was -- no worse than before.
        if (!WriteSpanOverlay(modelsFolder, region, span.name, offset, false, bytes, stem) ||
            !WriteSpanOverlay(modelsFolder, region, "section " + section->name + " in the region table",
                              section->tableEntryOffset + 0x14, true, entry, tableKey)) {
            LOG_WARN("spans: could not move %S", file.c_str());
            continue;
        }
        LOG_WARN("spans: %S shared bytes with the span before it (%#llx..%#llx); moved to %#llx",
                 file.c_str(), (unsigned long long)span.fileOffset,
                 (unsigned long long)(span.fileOffset + span.byteCount), (unsigned long long)offset);
        highestEnd = offset + bytes.size();
        ++moved;
    }
    return moved;
}

void (*&BroughtSectionsWritten())(const std::wstring&, const std::wstring&) {
    static void (*hook)(const std::wstring&, const std::wstring&) = nullptr;
    return hook;
}

namespace {
// <REGION>-<number>-stream of a section past the game's own: its number, or 0.
u32 BroughtNumber(const std::wstring& key, const std::wstring& region) {
    if (key.compare(0, region.size() + 1, region + L"-") != 0) return 0;
    const wchar_t* at = key.c_str() + region.size() + 1;
    wchar_t* end = nullptr;
    const unsigned long number = std::wcstoul(at, &end, 10);
    return end != at && std::wcscmp(end, L"-stream") == 0 && number >= 2700 && number < 6400 ? (u32)number : 0;
}
} // namespace

size_t WriteSectionSpans(const std::vector<SectionSpan>& spans,
                         const std::vector<std::wstring>& superseded,
                         const std::wstring& modelsFolder, const std::wstring& region) {
    size_t written = 0;
    std::vector<std::wstring> writtenPaths;
    // The first edit of a section that was brought in keeps it as it was: the
    // span file is all there is of it.
    bool brought = false;
    for (const SectionSpan& span : spans) {
        const u32 number = span.layoutFile ? 0 : BroughtNumber(span.key, region);
        if (!number) continue;
        const std::wstring now = modelsFolder + L"\\" + span.key + L".frssection";
        const std::wstring base = modelsFolder + L"\\" + region + L"-" + std::to_wstring(number) + L"-base.original";
        if (::GetFileAttributesW(now.c_str()) == INVALID_FILE_ATTRIBUTES) continue;   // being brought in now
        brought = true;
        if (::GetFileAttributesW(base.c_str()) == INVALID_FILE_ATTRIBUTES && !::CopyFileW(now.c_str(), base.c_str(), TRUE)) {
            LOG_ERROR("could not keep %S as it was brought in; nothing written", now.c_str());
            return 0;
        }
    }
    for (const SectionSpan& span : spans) {
        if (WriteSpanOverlay(modelsFolder, region, span.name, span.fileOffset, span.layoutFile,
                             span.bytes, span.key)) {
            ++written;
            writtenPaths.push_back(modelsFolder + L"\\" + span.key + L".frssection");
        }
    }
    if (written != spans.size()) return written;

    for (const std::wstring& path : superseded) {
        bool rewritten = false;
        for (const std::wstring& done : writtenPaths)
            if (::lstrcmpiW(done.c_str(), path.c_str()) == 0) rewritten = true;
        if (rewritten) continue;   // the same file, just rewritten
        if (::DeleteFileW(path.c_str()))
            LOG_INFO("removed the superseded span %S", path.c_str());
        else
            LOG_WARN("could not remove %S", path.c_str());
    }
    if (brought && BroughtSectionsWritten()) BroughtSectionsWritten()(modelsFolder, region);
    return written;
}
