#include "nfs/World.h"

#include "nfs/ForeignModels.h"
#include "nfs/CustomRegions.h"

#include "io/MeshOverlay.h"
#include "io/TextureImport.h"
#include "nfs/Jdlz.h"
#include "nfs/EaCompress.h"
#include "nfs/NfswFormats.h"
#include "nfs/NfswCollision.h"

#include "core/Log.h"

#include <windows.h>

#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <iterator>
#include <string_view>

namespace nfs {

namespace {

bool ReadWholeFile(const std::wstring& path, std::vector<u8>& out);   // defined with the UG1 code

// The server names its holiday groups; the layout stores the same names as
// 33x hashes. Lower case and punctuation are part of the name; no normalising.
u32 SceneryGroupHash(const char* text) {
    u32 hash = 0xFFFFFFFFu;
    for (const unsigned char c : std::string_view(text)) hash = hash * 33u + c;
    return hash;
}

} // namespace

u64 PlacementKey(u32 modelHash, const Mat4& transform) {
    // Quantise so that values differing only by float noise agree. An eighth of
    // a unit is far below anything visible at this world scale, and the rotation
    // is folded in coarsely so two copies turned differently stay distinct.
    auto quantise = [](float v) { return (i64)std::lround(v * 8.0f); };

    u64 key = 1469598103934665603ull;                 // FNV-1a offset basis
    auto mix = [&key](u64 value) {
        key ^= value;
        key *= 1099511628211ull;
    };

    mix(modelHash);
    for (int axis = 0; axis < 3; ++axis)
        mix((u64)quantise(transform.m[3][axis]));
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            mix((u64)(i64)std::lround(transform.m[row][col] * 64.0f));
    return key;
}

size_t LoadedSection::ObjectCount() const {
    size_t total = 0;
    for (const SolidList& list : solidLists) total += list.objects.size();
    return total;
}

size_t LoadedSection::TriangleCount() const {
    size_t total = 0;
    for (const SolidList& list : solidLists)
        for (const SolidObject& object : list.objects)
            total += object.TriangleCount();
    return total;
}

bool LoadedSection::HoldsModel(u32 hash) const {
    for (const SolidList& list : solidLists)
        for (const SolidObject& object : list.objects)
            if (object.hash == hash) return true;
    return std::find(importedModels.begin(), importedModels.end(), hash) != importedModels.end();
}

const Aabb& LoadedSection::FocusBounds() const {
    if (terrainBounds.Valid()) return terrainBounds;
    if (trackBounds.Valid())   return trackBounds;
    return bounds;
}

std::vector<std::wstring> World::AvailableRegions(const std::wstring& tracksDirectory) {
    std::vector<std::wstring> regions;

    WIN32_FIND_DATAW find{};
    const std::wstring pattern = tracksDirectory + L"\\STREAM*.BUN";
    HANDLE handle = ::FindFirstFileW(pattern.c_str(), &find);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = find.cFileName;               // STREAML4RA.BUN
            if (name.size() <= 10) continue;
            // Underground 1's per-track parts, STREAML1RA_1001.BUN, are not regions.
            if (name.find(L'_') != std::wstring::npos) continue;
            name = name.substr(6, name.size() - 6 - 4);       // L4RA
            regions.push_back(name);
        } while (::FindNextFileW(handle, &find));
        ::FindClose(handle);
    }

    // NFS World has no STREAM<region>.BUN: the layout is <region>.BUN and its
    // payload is STREAM<region>_<number>.BUN / STREAM<region>_0x<hash>.BUN.
    // The exe is the marker: other games can have a layout without a single
    // stream too, and must not be listed or opened as World regions.
    const size_t slash = tracksDirectory.find_last_of(L"\\/");
    const std::wstring gameFolder = slash == std::wstring::npos ? L"" : tracksDirectory.substr(0, slash);
    const bool nfswInstall = !gameFolder.empty() &&
        ::GetFileAttributesW((gameFolder + L"\\nfsw.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (regions.empty() && nfswInstall) {
        WIN32_FIND_DATAW layoutFind{};
        HANDLE layouts = ::FindFirstFileW((tracksDirectory + L"\\*.BUN").c_str(), &layoutFind);
        if (layouts != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring name = layoutFind.cFileName;
                if (name.size() <= 4 || name.rfind(L"STREAM", 0) == 0) continue;
                const std::wstring stem = name.substr(0, name.size() - 4);
                WIN32_FIND_DATAW partFind{};
                HANDLE part = ::FindFirstFileW((tracksDirectory + L"\\STREAM" + stem + L"_*.BUN").c_str(),
                                               &partFind);
                if (part != INVALID_HANDLE_VALUE) {
                    ::FindClose(part);
                    regions.push_back(stem);
                }
            } while (::FindNextFileW(layouts, &layoutFind));
            ::FindClose(layouts);
        }
    }

    // The regions the editor made (nfs/CustomRegions.h), read through their source's files.
    if (!gameFolder.empty())
        for (const CustomRegion& custom : ReadCustomRegions(gameFolder))
            if (std::find(regions.begin(), regions.end(), custom.name) == regions.end() &&
                std::find(regions.begin(), regions.end(), custom.source) != regions.end())
                regions.push_back(custom.name);
    std::sort(regions.begin(), regions.end());
    regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
    return regions;
}

bool World::Open(const std::wstring& tracksDirectory, const std::wstring& region) {
    Close();

    // A region the editor made reads the files of the region it copies; its
    // edits keep its own name (nfs/CustomRegions.h).
    const size_t slash = tracksDirectory.find_last_of(L"\\/");
    const std::wstring files =
        slash == std::wstring::npos ? region : SourceRegion(tracksDirectory.substr(0, slash), region);
    emptyCity_ = false;
    if (files != region) {
        CustomRegion custom;
        emptyCity_ = FindCustomRegion(tracksDirectory.substr(0, slash), region, custom) && custom.empty;
        LOG_INFO("region %S: a copy of %S%s", region.c_str(), files.c_str(), emptyCity_ ? ", empty" : "");
    }

    // No layout file named after the region: Underground 1.
    if (::GetFileAttributesW((tracksDirectory + L"\\" + files + L".BUN").c_str()) == INVALID_FILE_ATTRIBUTES)
        return OpenUnderground1(tracksDirectory, region);

    // NFS World has a layout file but no single STREAM<region>.BUN; its
    // sections live in STREAM<region>_*.BUN files. Require nfsw.exe so a
    // damaged or foreign layout is not parsed with the World readers.
    const std::wstring gameFolder = slash == std::wstring::npos ? L"" : tracksDirectory.substr(0, slash);
    const bool nfswInstall = !gameFolder.empty() &&
        ::GetFileAttributesW((gameFolder + L"\\nfsw.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (nfswInstall &&
        ::GetFileAttributesW((tracksDirectory + L"\\STREAM" + files + L".BUN").c_str()) ==
            INVALID_FILE_ATTRIBUTES)
        return OpenNfsw(tracksDirectory, region);

    if (!layout_.Open(tracksDirectory + L"\\" + files + L".BUN"))
        return false;

    if (!stream_.Open(tracksDirectory + L"\\STREAM" + files + L".BUN")) {
        layout_.Close();
        return false;
    }

    // Visibility is optional: a region without it simply falls back to
    // drawing by distance, which is worse but not fatal.
    preculler_.Parse(layout_.Span());

    // The edits live beside the game, not in it, so they are gathered here and
    // applied to each mesh as its section is parsed. That way the viewport and
    // the running game are looking at the same geometry.
    overlays_.clear();
    if (!overlayFolder_.empty()) {
        const size_t loaded = ReadMeshOverlays(overlayFolder_, region, overlays_);
        if (loaded) LOG_INFO("%zu edited meshes loaded from the models folder", loaded);

        spans_.clear();
        const size_t spans = ReadSpanOverlays(overlayFolder_, region, spans_);
        LOG_INFO("models folder %S: %zu edited meshes, %zu rebuilt spans",
                 overlayFolder_.c_str(), loaded, spans);
    }

    // Whole regions and tracks brought into this one (io/RegionImport.h,
    // io/TrackImport.h) live only in the
    // region file the game is served: its table carries their entries and its
    // visibility their zones, beside everything the shipped file has at the
    // same offsets.
    std::vector<u8>& served = served_;
    served.clear();
    importBases_.clear();
    if (!overlayFolder_.empty() &&
        (::GetFileAttributesW((overlayFolder_ + L"\\imports-" + region + L".txt").c_str()) != INVALID_FILE_ATTRIBUTES ||
         ::GetFileAttributesW((overlayFolder_ + L"\\kn5maps-" + region + L".txt").c_str()) != INVALID_FILE_ATTRIBUTES)) {
        FileMap copy;
        if (copy.Open(overlayFolder_ + L"\\files\\TRACKS\\" + region + L".BUN")) {
            const ByteSpan bytes = copy.Span();
            served.assign(bytes.data, bytes.data + bytes.size);
            LOG_INFO("region %S: its table and zones read from the served copy (imports)", region.c_str());
        }
    }
    if (!table_.Parse(served.empty() ? layout_.Span() : ByteSpan{ served.data(), served.size() })) {
        Close();
        return false;
    }
    if (!served.empty()) preculler_.Parse(ByteSpan{ served.data(), served.size() });
    ownPastZ_ = OwnPastZ(gameFolder, region);
    if (!ownPastZ_.empty())
        LOG_INFO("region %S: the game's own table has %zu sections past Z (a map mod): theirs, not maps brought in", region.c_str(), ownPastZ_.size());
    // The table corrections come after it is parsed, so a section that moved is
    // looked for where its bytes now are.
    bool layoutEdited = false;
    for (const SpanOverlay& span : spans_)
        if (span.layoutFile) {
            table_.ApplyBytes(span.fileOffset, span.bytes.data(), span.bytes.size());
            layoutEdited = true;
        }
    // Edited visibility lists (ui/ZoneTools.h) are spans of the layout file
    // too: the zones are read again from the file as the game will see it.
    if (layoutEdited && served.empty()) {   // the served copy has the lists folded in
        const ByteSpan original = layout_.Span();
        std::vector<u8> patched(original.data, original.data + original.size);
        for (const SpanOverlay& span : spans_)
            if (span.layoutFile && span.fileOffset + span.bytes.size() <= patched.size())
                std::copy(span.bytes.begin(), span.bytes.end(), patched.begin() + (ptrdiff_t)span.fileOffset);
        preculler_.Parse(ByteSpan{ patched.data(), patched.size() });
    }

    OpenGlobalPacks(tracksDirectory);
    ReadRaceBarrierGroups();
    // An empty region has none of its source's moving objects (planes, trams,
    // doors): the region file the game reads has them taken out too
    // (io/RegionCreate.h, ApplyEmptyRegionLists).
    if (!emptyCity_) objectAnimations_.Parse(layout_.Span());

    region_ = region;
    sectionToLoaded_.assign(table_.Sections().size(), -1);
    return true;
}

bool World::OpenNfsw(const std::wstring& tracksDirectory, const std::wstring& region) {
    const size_t slash = tracksDirectory.find_last_of(L"\\/");
    const std::wstring gameFolder = slash == std::wstring::npos ? L"" : tracksDirectory.substr(0, slash);
    if (gameFolder.empty() ||
        ::GetFileAttributesW((gameFolder + L"\\nfsw.exe").c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    std::wstring layoutPath = tracksDirectory + L"\\" + region + L".BUN";
    bool unpackedLayout = false;
    if (!overlayFolder_.empty()) {
        const std::wstring saved = overlayFolder_ + L"\\files\\TRACKS\\" + region + L".BUN";
        if (::GetFileAttributesW(saved.c_str()) != INVALID_FILE_ATTRIBUTES) {
            layoutPath = saved;
            unpackedLayout = true;
        }
    }
    // An overlay layout is read into memory, not mapped: saving a rebuilt
    // section writes the same L5RA.BUN back, and a mapped file cannot be
    // replaced on Windows. The shipped layout keeps its mapping.
    if (unpackedLayout) {
        if (!ReadWholeFile(layoutPath, layoutUnpacked_)) return false;
    } else if (!layout_.Open(layoutPath)) {
        return false;
    }
    const ByteSpan layout = LayoutSpan();
    if (layout.empty() || !table_.ParseNfsw(layout)) {
        layout_.Close();
        layoutUnpacked_.clear();
        return false;
    }

    game_ = Game::World;
    region_ = region;
    tracksDirectory_ = tracksDirectory;
    ReadSceneryGroups(layout);
    NfswReadSmackableTypes(layout, smackableTypes_);
    ReloadSmackableAttributes();
    // NFS World has its own visibility-list layout. The renderer only draws
    // the sections this returns for the camera's zone; without it the editor
    // shows every preplaced/distant layer at once and low-detail copies end up
    // on top of the detailed roads.
    if (!preculler_.ParseNfsw(layout))
        LOG_WARN("NFS World visibility lists were not parsed");
    sectionFiles_.assign(table_.Sections().size(), {});
    sectionToLoaded_.assign(table_.Sections().size(), -1);
    OpenGlobalPacks(tracksDirectory);

    LOG_INFO("NFS World region %S: %zu section files, layout %zu bytes",
             region.c_str(), table_.Sections().size(), layout.size);
    return true;
}

std::wstring World::NfswSectionFileName(const Section& section) const {
    wchar_t name[64] = {};
    if (section.streamHash)
        ::swprintf_s(name, L"STREAM%s_0x%08X.BUN", region_.c_str(), section.streamHash);
    else
        ::swprintf_s(name, L"STREAM%s_%u.BUN", region_.c_str(), section.number);
    return name;
}

std::wstring World::NfswSectionPath(size_t index) const {
    const auto& sections = table_.Sections();
    if (index >= sections.size()) return {};
    return tracksDirectory_ + L"\\" + NfswSectionFileName(sections[index]);
}

std::vector<size_t> World::SectionsLoadedThroughout(const std::vector<Vec3>& points) const {
    std::vector<size_t> out;
    if (preculler_.IsEmpty() || points.empty()) return out;
    std::vector<u32> common;
    bool first = true;
    const auto narrow = [&](std::vector<u32> listed) {
        std::sort(listed.begin(), listed.end());
        if (first) { common = std::move(listed); first = false; return; }
        std::vector<u32> both;
        std::set_intersection(common.begin(), common.end(), listed.begin(), listed.end(), std::back_inserter(both));
        common.swap(both);
    };
    for (const Vec3& point : points) {
        std::vector<u32> listed;
        if (preculler_.VisibleAt(point, listed)) { narrow(std::move(listed)); continue; }
        // No zone claims it: the car keeps the zone it came from, any of the
        // ones around -- every one of them must load it.
        std::vector<std::vector<u32>> around;
        preculler_.ListsNear(point, 80.0f, around);
        for (auto& list : around) narrow(std::move(list));
    }
    for (size_t s = 0; s < loaded_.size(); ++s)
        if (loaded_[s]->info && !IsLibrary(*loaded_[s]) &&
            std::binary_search(common.begin(), common.end(), loaded_[s]->info->number))
            out.push_back(s);
    return out;
}

// 32-byte records {u32 hash, u32 polygon count, u8 1, char name[23]}, the
// first one "NONE". Read from the top level of the layout file.
void World::ReadRaceBarrierGroups() {
    raceGroups_.clear();
    ChunkReader reader(LayoutSpan(), 0);
    Chunk chunk;
    while (reader.Next(chunk)) {
        if (chunk.id != kChunkRaceBarrierGroups) continue;
        for (size_t at = 0; at + 32 <= chunk.data.size; at += 32) {
            const char* name = reinterpret_cast<const char*>(chunk.data.data + at + 9);
            raceGroups_.emplace_back(name, strnlen(name, 23));
        }
        break;
    }
    LOG_INFO("%zu race barrier groups", raceGroups_.size());
}

// 0x30300102: 52-byte entries {name[24], first frame hash, frame count, fps,
// 16 bytes unknown}; 0x30300103: every entry's frames in turn, 16 bytes each
// with the texture hash first.
void World::ReadTextureAnimations(const Chunk& container) {
    ByteSpan entries, frames;
    ChunkReader reader = ChunkReader::Children(container);
    Chunk child;
    while (reader.Next(child)) {
        if (child.id == 0x30300102u) entries = child.data;
        else if (child.id == 0x30300103u) frames = child.data;
    }
    size_t next = 0;
    for (size_t at = 0; at + 52 <= entries.size; at += 52) {
        TextureAnimation animation;
        const char* name = reinterpret_cast<const char*>(entries.data + at);
        animation.name.assign(name, strnlen(name, 24));
        const u32 hash = entries.read<u32>(at + 24);
        const u32 count = entries.read<u32>(at + 28);
        animation.fps = (float)entries.read<u32>(at + 32);
        for (u32 k = 0; k < count && (next + 1) * 16 <= frames.size; ++k, ++next)
            animation.frames.push_back(frames.read<u32>(next * 16));
        if (animation.frames.size() > 1 && animation.fps > 0.0f) {
            LOG_INFO("texture animation %s: %zu frames at %.0f/s", animation.name.c_str(), animation.frames.size(),
                     animation.fps);
            textureAnimations_[hash] = std::move(animation);
        }
    }
}

void World::ReadSceneryGroups(ByteSpan layout) {
    sceneryGroups_.clear();
    sceneryEntries_.clear();
    ChunkReader reader(layout, 0);
    Chunk chunk;
    while (reader.Next(chunk)) {
        if (chunk.id == 0x34109u) {
            const ByteSpan data = chunk.data;
            size_t at = 0;
            while (at + 25 <= data.size) {
                const i16 count = data.read<i16>(at + 14);
                if (count < 0) break;
                const size_t stride = ((size_t)count * 2 + 25) & ~(size_t)3;
                if (stride < 24 || at + stride > data.size) break;
                const u32 hash = data.read<u32>(at + 8);
                SceneryGroup group;
                group.id = data.read<u16>(at + 12);
                group.entries.reserve((size_t)count);
                for (u32 i = 0; i < (u32)count; ++i)
                    group.entries.push_back(data.read<u16>(at + 20 + (size_t)i * 2));
                if (hash && !group.entries.empty()) sceneryGroups_[hash] = std::move(group);
                at += stride;
            }
        } else if (chunk.id == 0x34108u) {
            const size_t count = chunk.data.size / 6;
            sceneryEntries_.resize(count);
            for (size_t i = 0; i < count; ++i) {
                SceneryEntry& entry = sceneryEntries_[i];
                entry.chunk    = chunk.data.read<u16>(i * 6);
                entry.instance = chunk.data.read<u16>(i * 6 + 2);
                entry.flags    = chunk.data.read<u16>(i * 6 + 4);
            }
        }
    }
    LOG_INFO("NFS World scenery: %zu groups, %zu table entries",
             sceneryGroups_.size(), sceneryEntries_.size());
}

void World::HideEntry(size_t entry) {
    if (entry >= sceneryEntries_.size()) return;
    const SceneryEntry& source = sceneryEntries_[entry];
    const auto chunk = chunkInstances_.find(source.chunk);
    if (chunk == chunkInstances_.end() ||
        source.instance >= chunk->second.recordToInstance.size())
        return;
    const u32 instance = chunk->second.recordToInstance[source.instance];
    if (instance == ~0u) return;
    holidayHidden_.insert(((u64)chunk->second.section << 32) | instance);
}

bool World::PlainSceneryFlags(u16 entry, u32 chunk, u32 record, u16& flags) const {
    if (entry >= sceneryEntries_.size()) return false;
    const SceneryEntry& binding = sceneryEntries_[entry];
    if (binding.chunk != chunk || binding.instance != record || (binding.flags & 0x18)) return false;
    flags = binding.flags;
    return true;
}

std::optional<NfswSmackablePlacement> World::SmackablePlacement(const LoadedSection& section, size_t index) const {
    const auto* link = FindSmackableLink(section, index);
    if (!link || link->box == SIZE_MAX) return std::nullopt;
    return NfswSmackablePlacement{ *link, section.smackableBoxes[link->box],
        section.scenery.instances[index].transform, sceneryEntries_[link->entry].flags };
}

const NfswSmackableLink* World::FindSmackableLink(const LoadedSection& section, size_t index) const {
    const auto shape = section.smackableScenery.find(index);
    return shape == section.smackableScenery.end() ? nullptr : &section.smackableLinks[shape->second];
}

bool World::RebindSmackable(LoadedSection& section, size_t index, u32 key) const {
    const auto binding = section.smackableScenery.find(index);
    if (binding == section.smackableScenery.end() || !FindSmackableAttributes(key)) return false;
    auto& link = section.smackableLinks[binding->second];
    if (link.physics != key) {
        link.physics = key;
        section.placementsChanged = true;
    }
    return true;
}

bool World::RebindSmackable(LoadedSection& section, PlacedInstance& item, u32 key) {
    if (!item.smackable || !FindSmackableAttributes(key)) return false;
    if (item.originalRecord != ~0u) {
        const auto [source, index] = SmackableSource(item);
        if (!source || !RebindSmackable(*source, index, key)) return false;
    }
    if (item.smackable->link.physics != key) {
        item.smackable->link.physics = key;
        section.placementsChanged = true;
    }
    return true;
}

std::pair<LoadedSection*, size_t> World::SmackableSource(const PlacedInstance& item) {
    for (const auto& source : loaded_) {
        if (!source->info || source->info->number != item.originalSection) continue;
        const auto& instances = source->scenery.instances;
        for (size_t i = 0; i < instances.size(); ++i)
            if (instances[i].sceneryNumber == item.originalSceneryNumber && instances[i].record == item.originalRecord)
                return { source.get(), i };
    }
    return { nullptr, SIZE_MAX };
}

NfswSmackableLink* World::SmackableState::Link() const {
    if (placement) {
        if (index >= section->placements.size()) return nullptr;
        auto& item = section->placements[index].instance.smackable;
        return item ? &item->link : nullptr;
    }
    return index < section->smackableLinks.size() ? &section->smackableLinks[index] : nullptr;
}

bool World::SmackableState::Changed() const {
    const auto* link = Link();
    return link && (link->physics != physics || link->halfSizes != halfSizes);
}

void World::SmackableState::Restore() const {
    if (auto* link = Link()) {
        link->physics = physics;
        link->halfSizes = halfSizes;
        section->placementsChanged = placementsChanged;
    }
}

std::vector<World::SmackableState> World::CaptureSmackable(LoadedSection& section, size_t index, bool placement) {
    std::vector<SmackableState> states;
    const auto capture = [&states](LoadedSection& owner, size_t linkIndex, bool placed) {
        SmackableState state{ &owner, linkIndex, placed, owner.placementsChanged, 0, std::nullopt };
        if (const auto* link = state.Link()) {
            state.physics = link->physics;
            state.halfSizes = link->halfSizes;
            states.push_back(state);
        }
    };
    const auto captureNative = [&capture](LoadedSection& owner, size_t sceneryIndex) {
        const auto binding = owner.smackableScenery.find(sceneryIndex);
        if (binding != owner.smackableScenery.end()) capture(owner, binding->second, false);
    };

    if (placement) {
        capture(section, index, true);
        if (!states.empty()) {
            const auto& item = section.placements[index].instance;
            if (item.originalRecord != ~0u) {
                const auto [source, sourceIndex] = SmackableSource(item);
                if (source) captureNative(*source, sourceIndex);
            }
        }
    } else {
        captureNative(section, index);
    }
    return states;
}

bool World::ResizeSmackableBox(LoadedSection& section, size_t index, const NfswSmackableHalfSizes& sizes) {
    const auto binding = section.smackableScenery.find(index);
    if (binding == section.smackableScenery.end()) return false;
    auto& link = section.smackableLinks[binding->second];
    if (!link.singleBox || *std::min_element(sizes.begin(), sizes.end()) <= 0) return false;
    if (link.halfSizes != sizes) {
        link.halfSizes = sizes;
        section.placementsChanged = true;
    }
    return true;
}

bool World::ResizeSmackableBox(LoadedSection& section, PlacedInstance& item, const NfswSmackableHalfSizes& sizes) {
    if (!item.smackable || !item.smackable->link.singleBox || *std::min_element(sizes.begin(), sizes.end()) <= 0)
        return false;
    if (item.originalRecord != ~0u) {
        const auto [source, index] = SmackableSource(item);
        if (!source || !ResizeSmackableBox(*source, index, sizes)) return false;
    }
    if (item.smackable->link.halfSizes != sizes) {
        item.smackable->link.halfSizes = sizes;
        section.placementsChanged = true;
    }
    return true;
}

const NfswSmackableAttributes* World::FindSmackableAttributes(u32 key) const {
    const auto found = smackableAttributes_.find(key);
    return found == smackableAttributes_.end() ? nullptr : &found->second;
}

bool World::ReloadSmackableAttributes() {
    smackableAttributes_.clear();
    smackableAttributeOverlay_ = false;
    if (!IsWorld()) return false;

    const auto path = NfswAttributesFile(&smackableAttributeOverlay_);
    if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    FileMap file;
    if (!file.Open(path) || !NfswReadSmackableAttributes(file.Span(), smackableAttributes_)) {
        LOG_WARN("NFS World smackable collections could not be read from %S", path.c_str());
        return false;
    }
    LOG_INFO("NFS World: %zu smackable collections from %S", smackableAttributes_.size(), path.c_str());
    return true;
}

std::wstring World::NfswAttributesFile(bool* overlay) const {
    if (overlay) *overlay = false;
    if (!overlayFolder_.empty()) {
        const auto path = overlayFolder_ + L"\\" + kNfswAttributesOverlayPath;
        const DWORD attributes = ::GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (overlay) *overlay = true;
            return path;
        }
    }
    const size_t slash = tracksDirectory_.find_last_of(L"\\/");
    return tracksDirectory_.substr(0, slash) + L"\\" + kNfswAttributesPath;
}

void World::HideSceneryGroup(u32 hash, bool hide) {
    const auto group = sceneryGroups_.find(hash);
    if (group == sceneryGroups_.end()) return;
    for (const u16 entry : group->second.entries) {
        if (entry >= sceneryEntries_.size()) continue;
        const SceneryEntry& source = sceneryEntries_[entry];
        const auto chunk = chunkInstances_.find(source.chunk);
        if (chunk == chunkInstances_.end() ||
            source.instance >= chunk->second.recordToInstance.size())
            continue;
        const u32 instance = chunk->second.recordToInstance[source.instance];
        if (instance == ~0u) continue;
        const u64 key = ((u64)chunk->second.section << 32) | instance;
        if (hide) holidayHidden_.insert(key);
        else      holidayHidden_.erase(key);
    }
}

void World::SetHoliday(Holiday holiday) {
    holiday_ = holiday;
    holidayHidden_.clear();

    struct Choice {
        Holiday      id;
        const char*  on;
        const char*  off;
    };
    static const Choice choices[] = {
        { Holiday::Halloween,   "SCENERY_GROUP_HALLOWEEN",   "SCENERY_GROUP_HALLOWEEN_DISABLE" },
        { Holiday::Oktoberfest, "SCENERY_GROUP_OKTOBERFEST", "SCENERY_GROUP_OKTOBERFEST_DISABLE" },
        { Holiday::Christmas,   "SCENERY_GROUP_CHRISTMAS",   "SCENERY_GROUP_CHRISTMAS_DISABLE" },
        { Holiday::Valentines,  "SCENERY_GROUP_VALENTINES",  "SCENERY_GROUP_VALENTINES_DISABLE" },
        { Holiday::NewYears,    "SCENERY_GROUP_NEWYEARS",    "SCENERY_GROUP_NEWYEARS_DISABLE" },
        { Holiday::TopGear,     "SCENERY_GROUP_TOPGEAR",     "SCENERY_GROUP_TOPGEAR_DISABLE" },
    };

    // The entry flags say which placements the groups own: 0x10 is set on
    // every holiday, Top Gear and track-barrier entry and on nothing else
    // (DisableAllSceneryGroups ORs 0x18 into exactly those at shutdown).
    // Each pair also has a _DISABLE list standing in for the plain world --
    // the Christmas pair swaps the golf course for its snow version, the Top
    // Gear pair swaps the plain billboards. Every group starts hidden, then
    // the selected holiday's own group and everyone else's disable list come
    // back: that is what free roam sees, and Normal is simply the case where
    // no holiday is selected. All is the diagnostic view: only the disable
    // lists stay hidden, so every group shows at once.
    if (holiday == Holiday::All) {
        for (const Choice& choice : choices)
            HideSceneryGroup(SceneryGroupHash(choice.off), true);
    } else {
        for (size_t entry = 0; entry < sceneryEntries_.size(); ++entry)
            if (sceneryEntries_[entry].flags & 0x10) HideEntry(entry);
        for (const Choice& choice : choices) {
            if (choice.id == holiday)
                HideSceneryGroup(SceneryGroupHash(choice.on), false);
            else
                HideSceneryGroup(SceneryGroupHash(choice.off), false);
        }
    }
    LOG_INFO("NFS World scenery groups %d: %zu instances hidden",
             (int)holiday, holidayHidden_.size());
}

bool World::HolidayHides(u32 sectionNumber, int instance) const {
    if (instance < 0 || holidayHidden_.empty()) return false;
    return holidayHidden_.find(((u64)sectionNumber << 32) | (u32)instance) != holidayHidden_.end();
}

size_t World::SceneryOverrideCount() const {
    return sceneryEntries_.size();
}

void World::RegisterNfswAnimations(const TexturePack& pack) {
    for (const TextureFrameAnimation& source : pack.Animations()) {
        if (source.frames.size() < 2 || source.fps <= 0.0f) continue;
        // Materials can name any frame of the cycle, not the slot's key hash.
        // Register each frame so that material starts its cycle there.
        for (size_t i = 0; i < source.frames.size(); ++i) {
            TextureAnimation animation;
            animation.name       = source.name;
            animation.frames     = source.frames;
            animation.fps        = source.fps;
            animation.startFrame = (u8)i;
            textureAnimations_.emplace(source.frames[i], std::move(animation));
        }
    }
}

std::string World::RaceBarrierGroupName(u8 group) const {
    if (group == 0) return "NONE";
    if (group < raceGroups_.size()) return raceGroups_[group];
    return "GROUP_" + std::to_string(group);
}

void World::Close() {
    region_.clear();
    tracksDirectory_.clear();
    raceGroups_.clear();
    textureAnimations_.clear();
    sceneryGroups_.clear();
    sceneryEntries_.clear();
    chunkInstances_.clear();
    holidayHidden_.clear();
    holiday_ = Holiday::Normal;
    objectAnimations_.Clear();
    sceneryAnimations_.clear();
    layout_.Close();
    layoutUnpacked_.clear();
    layoutUnpacked_.shrink_to_fit();
    trackCollision_.clear();
    game_ = Game::Underground2;
    trackNumber_ = 0;
    stream_.Close();
    globalPacks_.clear();
    globalFiles_.clear();
    globalData_.clear();
    loaded_.clear();
    sectionFiles_.clear();
    smackableTypes_.clear();
    smackableAttributes_.clear();
    smackableAttributeOverlay_ = false;
    sectionToLoaded_.clear();
    modelsByHash_.clear();
    modelHome_.clear();
    instancedHashes_.clear();
    placements_.clear();
    instanceCount_ = 0;
    textureUsage_.clear();
    bounds_ = {};
}

// Whether a section's object lists are broken the way the editor up to 0.2.1
// wrote them: copying a model into a list whose first hash starts with the
// byte 0x11 (0x0E3EB411 in E25) dropped that byte as filler, so the hash
// table no longer holds one (hash, 0) pair per object. The game reads the
// table from the first byte of the chunk, takes hash bytes for model
// pointers, and crashes the next time a texture pack loads (SPEED2 0x493832).
// Read raw, without the reader's 0x11 filler removal that caused it.
static bool BrokenObjectTable(ByteSpan section) {
    const auto read = [](const u8* at) { u32 v; std::memcpy(&v, at, 4); return v; };
    const auto walk = [&](const u8* data, size_t size, auto&& each) {
        for (size_t at = 0; at + 8 <= size;) {
            const u32 id = read(data + at), length = read(data + at + 4);
            if (at + 8 + (size_t)length > size) return;
            each(id, data + at + 8, (size_t)length);
            at += 8 + (size_t)length;
        }
    };
    bool broken = false;
    walk(section.data, section.size, [&](u32 id, const u8* pack, size_t packSize) {
        if (id != kChunkSolidListPack) return;
        walk(pack, packSize, [&](u32 childId, const u8* header, size_t headerSize) {
            if (childId != 0x80134001u) return;
            u32 count = 0;
            bool haveCount = false, haveTable = false;
            size_t tableSize = 0;
            const u8* table = nullptr;
            walk(header, headerSize, [&](u32 partId, const u8* part, size_t partSize) {
                if (partId == 0x134002u && partSize >= 0x10) { count = read(part + 0x0C); haveCount = true; }
                if (partId == 0x134003u) { table = part; tableSize = partSize; haveTable = true; }
            });
            if (!haveCount || !haveTable) return;
            if (tableSize % 8 != 0 || tableSize / 8 != count) { broken = true; return; }
            for (size_t k = 0; k < count; ++k)
                if (read(table + k * 8 + 4) != 0) { broken = true; return; }
        });
    });
    return broken;
}

const LoadedSection* World::LoadSection(const Section& section) {
    const auto& sections = table_.Sections();
    const size_t index = (size_t)(&section - sections.data());
    if (index >= sections.size()) return nullptr;

    if (sectionToLoaded_[index] >= 0)
        return loaded_[(size_t)sectionToLoaded_[index]].get();

    // Mark as visited up front so a section without geometry is not re-parsed.
    sectionToLoaded_[index] = -2;

    const bool nfsw = IsWorld();
    const u64 bufferOffset = nfsw ? 0 : section.streamOffset;

    // A section that moved past the end of the file is not an error: its bytes
    // live in a span, and the check below would reject it for pointing at
    // nothing.
    bool relocated = false;
    if (!nfsw) {
        for (const SpanOverlay& span : spans_)
            if (!span.layoutFile && span.fileOffset == section.streamOffset) relocated = true;

        if (!relocated && section.streamOffset + section.streamSize > stream_.Size()) {
            LOG_WARN("section %s points outside the stream file", section.name.c_str());
            return nullptr;
        }
    }

    const ByteSpan buffer = SectionBytes(section);
    if (nfsw && buffer.empty()) {
        LOG_WARN("section %s has no readable bytes", section.name.c_str());
        return nullptr;
    }

    auto loadedSection = std::make_unique<LoadedSection>();
    loadedSection->info = &section;

    // When the section comes from an earlier save, the shipped scenery counts
    // say which records are the editor's own.
    std::vector<size_t> shippedInstances;
    const bool fromSpan = !nfsw && !buffer.empty() && (buffer.data < stream_.Span().data ||
                                    buffer.data >= stream_.Span().data + stream_.Size());
    if (const ByteSpan original = fromSpan ? ShippedSection(section) : ByteSpan{}; !original.empty()) {
        ChunkReader shipped(original, section.originalStreamOffset);
        Chunk chunk;
        while (shipped.Next(chunk)) {
            if (chunk.id != kChunkTrackScenery) continue;
            SceneryChunkInfo info;
            ReadSceneryChunk(ByteSpan{ chunk.raw.data - 8, chunk.raw.size + 8 },
                             chunk.headerOffset, info);
            shippedInstances.push_back(info.instanceCount);
        }
    }
    size_t sceneryIndex = 0;
    std::vector<Chunk> animationChunks;

    ChunkReader reader(buffer, bufferOffset);
    Chunk chunk;
    while (reader.Next(chunk)) {
        if (nfsw) {
            switch (chunk.id) {
                case kChunkSmackableSpawners:
                    NfswReadSmackableBoxes(chunk, smackableTypes_, loadedSection->smackableBoxes,
                                          loadedSection->smackableLinks);
                    continue;
                case kChunkSceneryAnimHeader:
                case kChunkSceneryAnimFrames:
                case kChunkSceneryAnimNode:
                case kChunkSceneryAnimTree:
                case kChunkSceneryAnimEnd:
                    animationChunks.push_back(chunk);
                    continue;
                default:
                    break;
            }
        }
        if (chunk.id == kChunkSolidListPack) {
            SolidList list;
            const bool parsed = nfsw ? NfswParseSolidList(chunk, list) : ParseSolidList(chunk, list);
            if (parsed) {
                // An edited mesh replaces its positions here, before anything
                // measures bounds or uploads it, so every consumer sees the
                // shape the game will be handed and not the shipped one.
                if (!nfsw && !overlays_.empty()) {
                    for (SolidObject& object : list.objects) {
                        const auto found = overlays_.find(object.hash);
                        if (found == overlays_.end()) continue;
                        if (found->second.size() != object.vertices.size()) {
                            LOG_WARN("edited mesh '%s' has %zu vertices against the "
                                     "game's %zu, so it was ignored",
                                     object.name.c_str(), found->second.size(),
                                     object.vertices.size());
                            continue;
                        }

                        for (size_t i = 0; i < object.vertices.size(); ++i)
                            object.vertices[i].position = found->second[i];

                        object.bounds = {};
                        for (const SolidVertex& vertex : object.vertices)
                            object.bounds.Add(vertex.position);
                    }
                }

                loadedSection->solidLists.push_back(std::move(list));
            }
        } else if (chunk.id == kChunkTrackScenery) {
            const ByteSpan whole{ chunk.raw.data - 8, chunk.raw.size + 8 };
            SceneryChunkInfo info;
            if (nfsw) {
                NfswSceneryChunkInfo nfswInfo;
                if (!NfswReadSceneryChunk(whole, bufferOffset, nfswInfo)) continue;
                loadedSection->sceneryNumbers.push_back(nfswInfo.number);

                Scenery& scenery = loadedSection->scenery;
                const size_t before = scenery.instances.size();
                ChunkInstances& placed = chunkInstances_[nfswInfo.number];
                placed.section = section.number;
                if (!NfswParseScenery(chunk, scenery, &placed.recordToInstance)) continue;
                for (size_t i = before; i < scenery.instances.size(); ++i)
                    scenery.instances[i].sceneryNumber = nfswInfo.number;
                continue;
            }

            ReadSceneryChunk(whole, chunk.headerOffset, info);
            loadedSection->sceneryNumbers.push_back(info.number);

            // Opt-in check of the scenery writer: FRS_SCENERY_SELFTEST=1.
            static const bool selfTest = std::getenv("FRS_SCENERY_SELFTEST") != nullptr;
            if (selfTest) {
                std::vector<u8> same, grown;
                std::wstring error;
                std::string why, whyGrown;
                const bool identical = AppendScenery(whole, chunk.headerOffset, {}, same, error) &&
                                       same.size() == whole.size &&
                                       std::memcmp(same.data(), whole.data, whole.size) == 0;
                const bool valid = ValidateScenery(whole, chunk.headerOffset, why);

                // And with three made-up placements appended: the result has
                // to be a valid tree holding every record once.
                bool grownValid = false;
                std::vector<PlacedInstance> probe(3);
                for (size_t p = 0; p < probe.size(); ++p) {
                    probe[p].modelHash = 0x12345678u + (u32)p;
                    probe[p].modelName = "SELFTEST";
                    probe[p].transform = Mat4::Translation(
                        { section.position.x + p * 7.0f, section.position.y, section.position.z });
                    probe[p].modelBounds.Add({ -1, -1, 0 });
                    probe[p].modelBounds.Add({ 1, 1, 2 });
                }
                if (AppendScenery(whole, chunk.headerOffset, probe, grown, error)) {
                    SceneryChunkInfo grownInfo;
                    grownValid = ValidateScenery(ByteSpan{ grown.data(), grown.size() },
                                                 chunk.headerOffset, whyGrown) &&
                                 ReadSceneryChunk(ByteSpan{ grown.data(), grown.size() },
                                                  chunk.headerOffset, grownInfo) &&
                                 grownInfo.instanceCount == info.instanceCount + 3;
                }
                LOG_INFO("scenery self-test %s #%u: re-encode %s, shipped tree %s, grown %s",
                         section.name.c_str(), info.number, identical ? "identical" : "DIFFERENT",
                         valid ? "valid" : why.c_str(),
                         grownValid ? "valid" : (whyGrown.empty() ? "FAILED" : whyGrown.c_str()));
            }

            Scenery& scenery = loadedSection->scenery;
            const size_t before = scenery.instances.size();
            ParseScenery(chunk, scenery, IsUnderground1());
            for (size_t i = before; i < scenery.instances.size(); ++i)
                scenery.instances[i].sceneryNumber = info.number;

            const size_t k = sceneryIndex++;
            if (k < shippedInstances.size() && info.instanceCount > shippedInstances[k] &&
                scenery.instances.size() - before == info.instanceCount) {
                std::vector<PlacedInstance> placed;
                ReadSceneryPlacements(whole, chunk.headerOffset, shippedInstances[k], placed);
                scenery.instances.resize(before + shippedInstances[k]);
                LOG_INFO("section %s: %zu objects placed by the editor read back", section.name.c_str(),
                         placed.size());
                for (PlacedInstance& p : placed)
                    loadedSection->placements.push_back({ info.number, std::move(p) });
            }
        } else if (chunk.id == kChunkCollisionPack) {
            if (nfsw) continue;   // NFS World collision (0x3B800) is not decoded
            CollisionPack pack;
            if (ParseCollision(chunk, pack)) {
                // Opt-in check that the encoder reproduces the shipped pack:
                // set FRS_COLLISION_SELFTEST=1 before starting the editor.
                static const bool selfTest = std::getenv("FRS_COLLISION_SELFTEST") != nullptr;
                if (selfTest) {
                    std::vector<u8> encoded;
                    std::wstring error;
                    const size_t originalSize = (size_t)chunk.raw.size + 8;
                    const u8* original = chunk.raw.data - 8;
                    const bool same = EncodeCollision(pack, encoded, error) &&
                                      encoded.size() == originalSize &&
                                      std::memcmp(encoded.data(), original, originalSize) == 0;
                    size_t firstDiff = 0;
                    while (!same && firstDiff < std::min(encoded.size(), originalSize) &&
                           encoded[firstDiff] == original[firstDiff]) ++firstDiff;
                    LOG_INFO("collision self-test %s: %s (%zu vs %zu bytes, first difference at %zu)",
                             section.name.c_str(), same ? "identical" : "DIFFERENT",
                             encoded.size(), originalSize, same ? (size_t)0 : firstDiff);
                }
                loadedSection->collision.push_back(std::move(pack));
            }
        } else if (chunk.id == kChunkTexturePack) {
            auto pack = std::make_unique<TexturePack>();
            const bool parsed = nfsw ? pack->ParseNfsw(chunk) : pack->Parse(chunk);
            if (parsed) {
                if (nfsw) RegisterNfswAnimations(*pack);
                loadedSection->texturePacks.push_back(std::move(pack));
            }
        } else if (!nfsw && chunk.id == 0xB0300100u) {
            ReadTextureAnimations(chunk);
        }
    }

    // Written by an older editor with a broken object list: rebuilt from the
    // shipped bytes and its edits at the next save, which lists the objects
    // again the way the game reads them.
    if (fromSpan && BrokenObjectTable(buffer)) {
        loadedSection->placementsChanged = true;
        loadedSection->brokenObjectList = true;
        LOG_WARN("section %s: its object list was written broken by an older version "
                 "(the game crashes at 0x493832); it is rebuilt at the next save", section.name.c_str());
    }

    for (size_t link = 0; link < loadedSection->smackableLinks.size(); ++link) {
        const u32 entry = loadedSection->smackableLinks[link].entry;
        if (entry >= sceneryEntries_.size()) continue;
        const SceneryEntry& reference = sceneryEntries_[entry];
        const auto chunkAt = chunkInstances_.find(reference.chunk);
        if (chunkAt == chunkInstances_.end() || chunkAt->second.section != section.number ||
            reference.instance >= chunkAt->second.recordToInstance.size()) continue;
        const u32 instanceIndex = chunkAt->second.recordToInstance[reference.instance];
        if (instanceIndex == ~0u) continue;
        const auto [binding, inserted] = loadedSection->smackableScenery.emplace(instanceIndex, link);
        if (!inserted && loadedSection->smackableLinks[binding->second].box == SIZE_MAX)
            binding->second = link;
    }

    if (nfsw && !overlayFolder_.empty() && !loadedSection->scenery.instances.empty()) {
        const auto overlay = overlayFolder_ + L"\\files\\TRACKS\\" + NfswSectionFileName(section);
        if (::GetFileAttributesW(overlay.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::vector<u8> bytes;
            if (ReadWholeFile(tracksDirectory_ + L"\\" + NfswSectionFileName(section), bytes)) {
                const Scenery stock = NfswReadSectionScenery({ bytes.data(), bytes.size() });
                loadedSection->nfswEditedScenery = NfswChangedPlacements(stock, loadedSection->scenery);
            }
        }
    }

    if (nfsw && !animationChunks.empty()) {
        std::vector<NfswObjectAnimation> animations;
        NfswParseAnimations(animationChunks, animations);
        for (NfswObjectAnimation& animation : animations)
            if (animation.guid) sceneryAnimations_[animation.guid] = std::move(animation);
    }

    if (nfsw && section.number == kNfswCollisionSection) {
        CollisionPack walls;
        walls.sectionNumber = section.number;
        if (NfswReadCollisionWalls(buffer, walls.polygons)) {
            for (const CollisionPolygon& wall : walls.polygons)
                for (const Vec3& point : wall.corners) walls.bounds.Add(point);
            loadedSection->collision.push_back(std::move(walls));
            NfswReadNativeCollision(buffer, loadedSection->collision);
        } else {
            LOG_WARN("NFS World editable walls could not be read");
        }
    }

    if (IsUnderground1()) {
        const auto found = trackCollision_.find(section.number);
        if (found != trackCollision_.end()) loadedSection->collision.push_back(found->second);
    }

    // An empty region (nfs/CustomRegions.h): none of the source's city. Every
    // shipped object of a positioned section counts as removed -- hidden here,
    // and written with its matrix zeroed whenever the section is saved -- and
    // the shipped collision of a section the editor has not written yet starts
    // empty; one it wrote holds its own collision already. The libraries (X, Y,
    // Z: models with no place of their own) stay as they are.
    // In the libraries, what the game hides until a scenery group or an
    // animation shows it (instance flag 0x10: the jumbo planes in Z0, shown
    // only by their animation, which an empty region does not have).
    if (emptyCity_ && section.number >= 2400 && section.number < 2700)
        for (const SceneryInstance& instance : loadedSection->scenery.instances) {
            if (instance.flags & 0x10) {
                loadedSection->removedNatives.push_back({ instance.sceneryNumber, instance.record });
                continue;
            }
            const SolidObject* model = FindModel(loadedSection->scenery.ModelHash(instance));
            LOG_INFO("empty region: %s keeps %s (flags %04X): always loaded", section.name.c_str(),
                     model ? model->name.c_str() : "?", instance.flags);
        }
    if (Emptied(section.number)) {
        for (const SceneryInstance& instance : loadedSection->scenery.instances) {
            loadedSection->removedNatives.push_back({ instance.sceneryNumber, instance.record });
            // A written section whose shipped objects are still in it (an
            // import rebuilt it from its bytes) still has the city: pending.
            const Mat4& m = instance.transform;
            bool zeroed = true;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) zeroed = zeroed && m.m[r][c] == 0.0f;
            if (fromSpan && !zeroed) loadedSection->emptyPending = true;
        }
        // The shipped collision starts empty. A written section keeps the
        // packs the editor wrote and loses the ones still as shipped.
        std::vector<u32> shippedPacks;
        if (fromSpan && section.originalStreamOffset + (u64)section.originalStreamSize <= stream_.Size()) {
            ChunkReader shipped(stream_.Span().sub(section.originalStreamOffset, section.originalStreamSize),
                                section.originalStreamOffset);
            Chunk shippedChunk;
            while (shipped.Next(shippedChunk)) {
                if (shippedChunk.id != kChunkCollisionPack) continue;
                CollisionPack pack;
                if (ParseCollision(shippedChunk, pack)) shippedPacks.push_back(CollisionFingerprint(pack));
            }
        }
        for (size_t k = 0; k < loadedSection->collision.size(); ++k) {
            CollisionPack& pack = loadedSection->collision[k];
            const bool asShipped = !fromSpan || (k < shippedPacks.size() && CollisionFingerprint(pack) == shippedPacks[k]);
            if (!asShipped || pack.polygons.empty()) continue;
            pack.polygons.clear();
            pack.gridRank.clear();
            if (fromSpan) loadedSection->emptyPending = true;
        }
    }

    if (loadedSection->solidLists.empty() && loadedSection->texturePacks.empty() &&
        loadedSection->scenery.Empty() && loadedSection->collision.empty() &&
        loadedSection->placements.empty() && loadedSection->sceneryNumbers.empty())
        return nullptr;

    for (SolidList& list : loadedSection->solidLists) {
        for (SolidObject& object : list.objects) {
            // Claim this placement. A later copy of the same mesh in the same
            // spot is redundant and must not be drawn again.
            if (!placements_.insert(PlacementKey(object.hash, object.transform)).second)
                object.duplicatePlacement = true;

            const Aabb worldBounds = object.WorldBounds();
            loadedSection->bounds.Add(worldBounds);
            if (object.IsBackdrop()) continue;
            loadedSection->trackBounds.Add(worldBounds);
            if (object.IsTerrain()) loadedSection->terrainBounds.Add(worldBounds);
        }
    }

    // Instances are the bulk of a section's content, so they have to be part of
    // its bounds or frustum culling would discard the props with their block.
    for (const SceneryInstance& instance : loadedSection->scenery.instances) {
        loadedSection->bounds.Add(instance.worldBounds);
        loadedSection->trackBounds.Add(instance.worldBounds);
    }

    // A scenery instance names a mesh by hash, so the index must point at the
    // copy that actually got uploaded -- never at one suppressed as a duplicate.
    for (const SolidList& list : loadedSection->solidLists)
        for (const SolidObject& object : list.objects)
            if (!object.duplicatePlacement) {
                modelsByHash_.emplace(object.hash, &object);
                modelHome_.emplace(object.hash, loaded_.size());
            }

    for (const SceneryInstance& instance : loadedSection->scenery.instances)
        instancedHashes_.insert(loadedSection->scenery.ModelHash(instance));

    for (const SolidList& list : loadedSection->solidLists)
        for (const SolidObject& object : list.objects)
            for (const SolidMaterial& material : object.materials)
                if (material.textureIndex < object.textureHashes.size())
                    textureUsage_[object.textureHashes[material.textureIndex]]++;

    instanceCount_ += loadedSection->scenery.instances.size();

    bounds_.Add(loadedSection->bounds);

    sectionToLoaded_[index] = (int)loaded_.size();
    loaded_.push_back(std::move(loadedSection));
    return loaded_.back().get();
}

void World::SetOverlayFolder(const std::wstring& folder) {
    overlayFolder_ = folder;
    // What was kept of a section before its first edit was named *.frsbase
    // once: the loader takes every *.frs* for an edit, and gave the game the
    // section as it was wherever the edit had not changed its size.
    WIN32_FIND_DATAW found{};
    HANDLE find = ::FindFirstFileW((folder + L"\\*-base.frsbase").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return;
    size_t renamed = 0;
    do {
        // One that is there under the new name already is the older, and stays.
        const std::wstring from = folder + L"\\" + found.cFileName;
        renamed += ::MoveFileW(from.c_str(), (from.substr(0, from.size() - 7) + L"original").c_str()) != 0;
    } while (::FindNextFileW(find, &found));
    ::FindClose(find);
    LOG_INFO("%zu kept sections renamed, out of the loader's sight", renamed);
}

ByteSpan World::ShippedSection(const Section& section) const {
    if (!Brought(section.number) || IsWorld() || IsUnderground1()) {
        if (section.originalStreamOffset + (u64)section.originalStreamSize > stream_.Size()) return {};
        return stream_.Span().sub(section.originalStreamOffset, section.originalStreamSize);
    }
    auto found = importBases_.find(section.number);
    if (found == importBases_.end()) {
        std::vector<u8> bytes;
        const std::wstring path = overlayFolder_ + L"\\" + region_ + L"-" + std::to_wstring(section.number) + L"-base.original";
        if (::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && ReadWholeFile(path, bytes) &&
            bytes.size() > sizeof(SpanOverlayHeader))
            bytes.erase(bytes.begin(), bytes.begin() + sizeof(SpanOverlayHeader));   // a copy of its span file
        else
            bytes.clear();
        found = importBases_.emplace(section.number, std::move(bytes)).first;
    }
    if (!found->second.empty()) return ByteSpan{ found->second.data(), found->second.size() };
    return SectionBytes(section);
}

ByteSpan World::SectionBytes(const Section& section) const {
    if (IsWorld()) {
        const auto& sections = table_.Sections();
        const size_t index = (size_t)(&section - sections.data());
        if (index >= sectionFiles_.size()) return {};
        std::vector<u8>& bytes = sectionFiles_[index];
        if (bytes.empty()) {
            std::wstring path = NfswSectionPath(index);
            // The editor shows what the game will read: a saved overlay wins
            // over the shipped file, exactly as FRSWorldLoaderNFSW does at run
            // time. Without it a reopened region would forget its own save.
            if (!overlayFolder_.empty()) {
                const std::wstring saved = overlayFolder_ + L"\\files\\TRACKS\\" +
                                           NfswSectionFileName(sections[index]);
                if (::GetFileAttributesW(saved.c_str()) != INVALID_FILE_ATTRIBUTES) path = saved;
            }
            if (!ReadWholeFile(path, bytes)) {
                LOG_WARN("could not read section file %S", path.c_str());
                return {};
            }
        }
        return ByteSpan{ bytes.data(), bytes.size() };
    }

    // A rebuilt section is read out of its span instead of out of the file. The
    // span holds the section whole, so it stands in for that range exactly.
    for (const SpanOverlay& span : spans_) {
        if (span.layoutFile || span.fileOffset != section.streamOffset) continue;
        return ByteSpan{ span.bytes.data(), span.bytes.size() };
    }
    return stream_.Span().sub(section.streamOffset, section.streamSize);
}

void World::LoadAllSections(void (*progress)(size_t, size_t, void*), void* userData) {
    const auto& sections = table_.Sections();
    for (size_t i = 0; i < sections.size(); ++i) {
        LoadSection(sections[i]);
        if (progress) progress(i + 1, sections.size(), userData);
    }

    // Underground 1's scenery names no models: name each after the model it
    // places, now that every section's models are known.
    if (IsUnderground1())
        for (auto& section : loaded_) NameUnderground1Scenery(*section);

    // NFS World stores four LOD hashes per scenery info. The first is the one
    // the renderer wants, but a few infos name a model that only another LOD
    // slot resolves; now that every section is loaded, fall back along them.
    if (IsWorld()) {
        // Z0 owns the files, but each native wall pack has its own section
        // number. Edit and redraw it with that section so dragging one wall
        // does not reupload the collision for the whole city.
        const Section* z0 = table_.FindByNumber(kNfswCollisionSection);
        if (z0) {
            const int home = sectionToLoaded_[(size_t)(z0 - sections.data())];
            if (home >= 0) {
                auto& packs = loaded_[(size_t)home]->collision;
                auto keep = packs.begin();
                for (CollisionPack& pack : packs) {
                    const Section* owner = table_.FindByNumber(pack.sectionNumber);
                    const int target = owner ? sectionToLoaded_[(size_t)(owner - sections.data())] : -1;
                    if (target >= 0 && target != home) {
                        loaded_[(size_t)target]->collision.push_back(std::move(pack));
                    } else {
                        if (&*keep != &pack) *keep = std::move(pack);
                        ++keep;
                    }
                }
                packs.erase(keep, packs.end());
            }
        }
        size_t fixed = 0, unresolved = 0;
        for (auto& section : loaded_)
            for (SceneryInfo& info : section->scenery.infos) {
                if (modelsByHash_.count(info.solidHash)) continue;
                bool found = false;
                for (size_t k = 1; k < 4 && info.raw.size() >= 0x18 + (k + 1) * 4; ++k) {
                    u32 hash = 0;
                    std::memcpy(&hash, info.raw.data() + 0x18 + k * 4, 4);
                    if (hash && modelsByHash_.count(hash)) {
                        info.solidHash = hash;
                        ++fixed;
                        found = true;
                        break;
                    }
                }
                if (!found) ++unresolved;
            }
        if (fixed || unresolved)
            LOG_INFO("scenery LOD fallback: %zu infos remapped, %zu still unresolved", fixed, unresolved);
    }

    // The group filter needs every section's chunk maps.
    if (IsWorld()) SetHoliday(holiday_);

    size_t objects = 0, triangles = 0;
    for (const auto& section : loaded_) {
        objects   += section->ObjectCount();
        triangles += section->TriangleCount();
    }
    LOG_INFO("region %ls: %zu sections with data, %zu objects, %zu triangles, "
             "%zu scenery instances (%zu distinct models placed)",
             region_.c_str(), loaded_.size(), objects, triangles,
             instanceCount_, instancedHashes_.size());
}

Aabb World::TrackBounds() const {
    // Built from the section table rather than the geometry. Terrain and props
    // routinely reach past the block that stores them -- in L4RB the terrain
    // spans 10 700 units while the section centres span only 3 300 -- so a box
    // grown from the meshes frames the camera several times too far back.
    Aabb bounds = table_.Bounds();
    if (!bounds.Valid()) return bounds_;

    bounds = Pad(bounds, SectionPadding());
    return bounds;
}

Aabb World::SectionBounds(const LoadedSection& section) const {
    if (section.info && (section.info->position.x != 0.0f || section.info->position.y != 0.0f)) {
        Aabb box;
        box.Add(section.info->position);
        return Pad(box, SectionPadding());
    }
    return section.FocusBounds();
}

float World::SectionPadding() const {
    // Half a section reaches from a centre to the edge of its own block. Regions
    // with a single positioned section have no spacing to measure, so fall back
    // to something on the scale of a city block.
    const float spacing = table_.TypicalSectionSpacing();
    return spacing > 0.0f ? spacing * 0.5f : 300.0f;
}

size_t World::ModelHome(u32 hash) const {
    const auto it = modelHome_.find(hash);
    return it == modelHome_.end() ? SIZE_MAX : it->second;
}

bool World::IsLibrary(const LoadedSection& section) const {
    return !section.info ||
           (section.info->position.x == 0.0f && section.info->position.y == 0.0f);
}

// A new model is built by rebuilding one of the section's own objects around
// the new mesh (SelectionImport's BuildAddedModel): a section without one -- the
// sky's, or one that only holds collision or placements -- cannot take it.
static bool HasModelToBuildFrom(const LoadedSection& section) {
    for (const SolidList& list : section.solidLists)
        for (const SolidObject& model : list.objects)
            if (model.vertexStride && !model.vertices.empty() &&
                model.name.find("SKY") == std::string::npos && model.name.find("PAN_") == std::string::npos)
                return true;
    return false;
}

std::optional<Vec3> World::RoadPlacementAnchor(const PlacedInstance& placement) const {
    if (!IsWorld()) return {};
    const SolidObject* model = FindModel(placement.modelHash);
    if (!model || !model->bounds.Valid()) return {};
    const bool baked = model->name.rfind("FRS_ROAD_", 0) == 0;
    if (!baked && (!model->HasNfswRoadSurface() ||
                   (!model->IsTerrain() && model->name.find("_CHOP_") == std::string::npos))) return {};

    const Aabb bounds = Transform(model->bounds, placement.transform);
    const Vec3 centre = bounds.Center();
    const Ray down{ { centre.x, centre.y, bounds.max.z + 1.0f }, { 0, 0, -1 } };
    float bestHit = 1e30f, nearest = 1e30f;
    Vec3 anchor = centre;
    for (const auto& material : model->materials) {
        if (!baked && !material.nfswRoadSurface) continue;
        const size_t end = std::min((size_t)material.firstIndex + material.indexCount, model->indices.size());
        for (size_t i = material.firstIndex; i + 2 < end; i += 3) {
            const auto a = model->indices[i], b = model->indices[i + 1], c = model->indices[i + 2];
            if (std::max({ a, b, c }) >= model->vertices.size()) continue;
            const Vec3 x = placement.transform.TransformPoint(model->vertices[a].position);
            const Vec3 y = placement.transform.TransformPoint(model->vertices[b].position);
            const Vec3 z = placement.transform.TransformPoint(model->vertices[c].position);
            const Vec3 normal = Cross(y - x, z - x);
            if (std::abs(normal.z) < 1e-6f || std::abs(normal.z) < Length(normal) * 0.35f) continue;
            const float hit = IntersectRayTriangle(down, x, y, z);
            if (hit >= 0.0f) bestHit = std::min(bestHit, hit);
            // The bounds centre can be outside a curved or L-shaped road mesh.
            const Vec3 middle = (x + y + z) * (1.0f / 3.0f);
            const float dx = middle.x - centre.x, dy = middle.y - centre.y;
            if (dx * dx + dy * dy < nearest) {
                nearest = dx * dx + dy * dy;
                anchor = middle;
            }
        }
    }
    return bestHit < 1e30f ? down.origin + down.direction * bestHit : anchor;
}

size_t World::SectionForPlacement(const Vec3& point) const {
    size_t best = SIZE_MAX, nearest = SIZE_MAX;
    float bestDistance = 1e30f, nearestDistance = 1e30f;
    std::vector<u32> visible;
    if (IsWorld()) preculler_.VisibleAt(point, visible);

    for (size_t i = 0; i < loaded_.size(); ++i) {
        const LoadedSection& candidate = *loaded_[i];
        if (!candidate.info || IsLibrary(candidate) || IsUnusedAlternate(*candidate.info)) continue;
        if (IsWorld()) {
            if (!visible.empty() &&
                !std::binary_search(visible.begin(), visible.end(), candidate.info->number))
                continue;
        } else if (!HasModelToBuildFrom(candidate)) continue;
        if (std::find(candidate.sceneryNumbers.begin(), candidate.sceneryNumbers.end(),
                      candidate.info->number) == candidate.sceneryNumbers.end())
            continue;

        const float dx = candidate.info->position.x - point.x;
        const float dy = candidate.info->position.y - point.y;
        const float distance = dx * dx + dy * dy;
        if (distance < nearestDistance) { nearestDistance = distance; nearest = i; }

        const Aabb& ground = candidate.terrainBounds;
        if (ground.Valid() && point.x >= ground.min.x && point.x <= ground.max.x &&
            point.y >= ground.min.y && point.y <= ground.max.y && distance < bestDistance) {
            bestDistance = distance;
            best = i;
        }
    }
    return best != SIZE_MAX ? best : nearest;
}

size_t World::SectionForPlacementAlong(const std::vector<Vec3>& points) const {
    if (points.empty()) return SIZE_MAX;
    Vec3 middle{};
    for (const Vec3& p : points) middle = middle + p;
    middle = middle * (1.0f / (float)points.size());
    if (preculler_.IsEmpty()) return SectionForPlacement(middle);
    const size_t usual = SectionForPlacement(middle);
    size_t best = SIZE_MAX;
    float bestDistance = 1e30f;
    for (size_t i : SectionsLoadedThroughout(points)) {
        const LoadedSection& candidate = *loaded_[i];
        if (!candidate.info || IsLibrary(candidate) || IsUnusedAlternate(*candidate.info)) continue;
        if (!IsWorld() && !HasModelToBuildFrom(candidate)) continue;
        if (std::find(candidate.sceneryNumbers.begin(), candidate.sceneryNumbers.end(), candidate.info->number) ==
            candidate.sceneryNumbers.end())
            continue;
        if (i == usual) return i;
        const float dx = candidate.info->position.x - middle.x, dy = candidate.info->position.y - middle.y;
        if (dx * dx + dy * dy < bestDistance) { bestDistance = dx * dx + dy * dy; best = i; }
    }
    return best;
}

std::vector<const SolidObject*> World::AllModels() const {
    std::vector<const SolidObject*> out;
    out.reserve(modelsByHash_.size());
    for (const auto& [hash, model] : modelsByHash_) out.push_back(model);
    std::sort(out.begin(), out.end(), [](const SolidObject* a, const SolidObject* b) {
        return a->name < b->name;
    });
    return out;
}

const SolidObject* World::FindModel(u32 hash) const {
    const auto it = modelsByHash_.find(hash);
    if (it != modelsByHash_.end()) return it->second;
    return foreignLookup_ ? FindForeignModel(hash) : nullptr;
}

std::vector<const Texture*> World::AllTextures() const {
    std::vector<const Texture*> result;
    std::unordered_set<u32> seen;

    for (const auto& section : loaded_) {
        for (const auto& pack : section->texturePacks) {
            for (const Texture& texture : pack->Textures()) {
                if (seen.insert(texture.hash).second)
                    result.push_back(&texture);
            }
        }
    }
    return result;
}

u32 World::TextureUsage(u32 hash) const {
    const auto it = textureUsage_.find(hash);
    return it == textureUsage_.end() ? 0u : it->second;
}

u32 World::NativeRoadTexture(const std::string& texture) const {
    if (!IsWorld()) return 0;
    std::string name = texture;
    for (char& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.rfind("RDP_", 0) != 0) return 0;

    const char* stock = "TRS_PAVA_01_D";
    if (name == "RDP_INTERSECTMIDTILE") stock = "TRS_PAVA_INT_01_D";
    else if (name == "RDP_INTERSECT_AA_WH") stock = "TRN_PAVA_PED_01_D";
    else if (name == "RDP_ROADSTRIP_MC") stock = "TRN_CONCRETEHORIZCUT_NL_01_D";
    else if (name.rfind("RDP_LANE", 0) == 0) {
        if (name.find("_YS_") != std::string::npos) stock = "TRN_PAVA_YL_01_D";
        else if (name.find("_YD_") != std::string::npos) stock = "TRN_PAVA_YDIAL_01_D";
        else if (name.find("_WD_") != std::string::npos) stock = "TRN_PAVA_WD_01_D";
        else if (name.find("_WS_") != std::string::npos || name.find("_WL_") != std::string::npos)
            stock = "TRN_PAVA_WL_01_D";
    } else if (const u32 original = TextureNameHash(name); TextureUsage(original) && FindTexture(original)) {
        return original;
    }

    for (const char* candidate : { stock, "TRS_PAVA_01_D", "TRS_PAVB_INT_01_D" }) {
        const u32 hash = TextureNameHash(candidate);
        if (TextureUsage(hash) && FindTexture(hash)) return hash;
    }
    return 0;
}

const Texture* World::FindTexture(u32 hash) const {
    for (const auto& section : loaded_)
        for (const auto& pack : section->texturePacks)
            if (const Texture* texture = pack->Find(hash)) return texture;
    return foreignLookup_ ? FindForeignTexture(hash) : nullptr;
}

const Texture* World::FindDisplayTexture(u32 hash) const {
    if (const Texture* texture = FindTexture(hash)) return texture;
    for (const auto& pack : globalPacks_)
        if (const Texture* texture = pack->Find(hash)) return texture;
    return nullptr;
}

// Optional: a missing file only leaves those textures grey, as before.
void World::OpenGlobalPacks(const std::wstring& tracksDirectory) {
    const size_t slash = tracksDirectory.find_last_of(L"\\/");
    const std::wstring game = slash == std::wstring::npos ? L"." : tracksDirectory.substr(0, slash);

    // The global packs, and the city's dynamic textures (TRACKS\LOC4DYNTEX.BIN):
    // the sky dome draws from those, which the game swaps with the weather.
    std::vector<std::wstring> paths;
    for (const wchar_t* name : { L"InGameCommon.bun", L"GLOBALB.BUN" }) paths.push_back(game + L"\\GLOBAL\\" + name);
    // Underground 1: its in-game packs and the track's own (TEX<n>TRACK.BIN).
    if (IsUnderground1()) {
        for (const wchar_t* name : { L"INGAMEB.BUN", L"DYNTEX.BIN" }) paths.push_back(game + L"\\GLOBAL\\" + name);
        paths.push_back(tracksDirectory + L"\\TEX" + std::to_wstring(trackNumber_) + L"TRACK.BIN");
    }
    WIN32_FIND_DATAW found{};
    HANDLE search = ::FindFirstFileW((tracksDirectory + L"\\LOC*DYNTEX.BIN").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do paths.push_back(tracksDirectory + L"\\" + found.cFileName);
        while (::FindNextFileW(search, &found));
        ::FindClose(search);
    }

    // NFS World keeps its shared effects and sky textures in GLOBAL\*.bin TPKs
    // and in the JDLZ-compressed GLOBAL\*.lzc containers.
    if (IsWorld()) {
        WIN32_FIND_DATAW globalFind{};
        HANDLE global = ::FindFirstFileW((game + L"\\GLOBAL\\*.bin").c_str(), &globalFind);
        if (global != INVALID_HANDLE_VALUE) {
            do paths.push_back(game + L"\\GLOBAL\\" + globalFind.cFileName);
            while (::FindNextFileW(global, &globalFind));
            ::FindClose(global);
        }
        global = ::FindFirstFileW((game + L"\\GLOBAL\\*.lzc").c_str(), &globalFind);
        if (global != INVALID_HANDLE_VALUE) {
            do paths.push_back(game + L"\\GLOBAL\\" + globalFind.cFileName);
            while (::FindNextFileW(global, &globalFind));
            ::FindClose(global);
        }
    }

    for (const std::wstring& path : paths) {
        if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;

        auto file = std::make_unique<FileMap>();
        if (!file->Open(path)) continue;
        const bool lzc = IsWorld() && file->Size() >= 4 &&
                         file->Span().read<u32>(0) == 0x66113388;
        // NFS World's GLOBAL folder mixes TPKs with other bin files; a pack
        // starts with the 0xB3300000 id.
        if (!lzc && IsWorld() &&
            (file->Size() < 8 || file->Span().read<u32>(0) != kChunkTexturePack))
            continue;

        ByteSpan data = file->Span();
        if (lzc) {
            std::vector<u8> unpacked;
            if (!LzcDecompress(file->Span(), unpacked)) {
                LOG_WARN("global .lzc %S did not decompress", path.c_str());
                continue;
            }
            globalData_.push_back(std::move(unpacked));
            data = { globalData_.back().data(), globalData_.back().size() };
            LOG_INFO("global .lzc %S: %zu bytes, first id %08X", path.c_str(), data.size,
                     data.read<u32>(0));
        }

        size_t packs = 0;
        const auto parsePack = [&](const Chunk& chunk) {
            auto pack = std::make_unique<TexturePack>();
            bool parsed = IsWorld() ? pack->ParseNfsw(chunk) : pack->Parse(chunk);
            if (!parsed && IsWorld()) parsed = pack->Parse(chunk);
            if (parsed) {
                if (IsWorld()) RegisterNfswAnimations(*pack);
                globalPacks_.push_back(std::move(pack));
                ++packs;
            }
        };
        if (lzc) {
            // The .lzc payload is a global database, not a chunk container of
            // its own; the TPKs sit inside it. Scan for their 0xB3300000 header.
            for (size_t at = 0; at + 8 <= data.size; at += 4) {
                if (data.read<u32>(at) != kChunkTexturePack) continue;
                const u32 size = data.read<u32>(at + 4);
                if (size < 8 || (u64)at + 8 + size > data.size) continue;
                Chunk chunk;
                chunk.id = kChunkTexturePack;
                chunk.headerOffset = at;
                chunk.dataOffset = at + 8;
                chunk.raw = ByteSpan{ data.data + at + 8, size };
                chunk.data = chunk.raw;
                parsePack(chunk);
            }
        } else {
            ChunkReader top(data, 0);
            Chunk chunk;
            while (top.Next(chunk)) {
                if (chunk.id == kChunkTexturePack) parsePack(chunk);
            }
        }
        LOG_INFO("global textures: %zu packs from %S", packs, path.c_str());
        if (!lzc) globalFiles_.push_back(std::move(file));
    }
}

// ---------------------------------------------------------------------------
// Underground 1
// ---------------------------------------------------------------------------

namespace {

bool ReadWholeFile(const std::wstring& path, std::vector<u8>& out) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = ::GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 31);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD read = 0;
        ok = ::ReadFile(file, out.data(), (DWORD)out.size(), &read, nullptr) && read == out.size();
    }
    ::CloseHandle(file);
    return ok;
}

// TRACKB<n>.LZC unpacked; a bundle left unpacked is taken as it is.
std::vector<u8> UnpackTrackBundle(const std::wstring& path) {
    std::vector<u8> file;
    if (!ReadWholeFile(path, file)) return {};
    if (file.size() >= 4 && std::memcmp(file.data(), "JDLZ", 4) == 0)
        return JdlzDecompress(ByteSpan{ file.data(), file.size() });
    return file;
}

ByteSpan TopLevelChunk(ByteSpan file, u32 id) {
    ChunkReader reader(file, 0);
    Chunk chunk;
    while (reader.Next(chunk))
        if (chunk.id == id) return chunk.data;
    return {};
}

constexpr u32 kChunkStreamSizesU1    = 0x00034108;   // {"--" size, region stream size, track part size}
constexpr u32 kChunkTrackCollisionU1 = 0x00034132;   // the whole track's collision polygons

std::vector<u32> TrackNumbersIn(const std::wstring& pattern, size_t digitsFrom) {
    std::vector<u32> numbers;
    WIN32_FIND_DATAW find{};
    HANDLE handle = ::FindFirstFileW(pattern.c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE) return numbers;
    do {
        const std::wstring name = find.cFileName;
        if (name.size() <= digitsFrom || !iswdigit(name[digitsFrom])) continue;
        numbers.push_back((u32)std::wcstoul(name.c_str() + digitsFrom, nullptr, 10));
    } while (::FindNextFileW(handle, &find));
    ::FindClose(handle);
    std::sort(numbers.begin(), numbers.end());
    numbers.erase(std::unique(numbers.begin(), numbers.end()), numbers.end());
    return numbers;
}

} // namespace

// Every track of a region has its own bundle over the region's one stream.
// The bundle to open is one whose stream sizes (0x00034108) name this stream:
// tried first are the tracks the region lists a part file for
// (STREAM<region>_<n>.BUN), an empty part -- a track with nothing of its own
// -- before the rest; then any other bundle, those whose number starts with
// the region's digit (L4RA -> 4xxx) first.
bool World::OpenUnderground1(const std::wstring& tracksDirectory, const std::wstring& region) {
    if (!stream_.Open(tracksDirectory + L"\\STREAM" + region + L".BUN")) return false;

    const std::vector<u32> parts =
        TrackNumbersIn(tracksDirectory + L"\\STREAM" + region + L"_*.BUN", 6 + region.size() + 1);
    const std::vector<u32> bundles = TrackNumbersIn(tracksDirectory + L"\\TRACKB*.LZC", 6);

    std::vector<u32> empty, full;
    for (u32 number : parts) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        const std::wstring part =
            tracksDirectory + L"\\STREAM" + region + L"_" + std::to_wstring(number) + L".BUN";
        if (!::GetFileAttributesExW(part.c_str(), GetFileExInfoStandard, &data)) continue;
        (data.nFileSizeLow == 0 && data.nFileSizeHigh == 0 ? empty : full).push_back(number);
    }
    const wchar_t digit = region.size() > 1 ? region[1] : L'?';
    std::vector<u32> sameDigit, otherDigit;
    for (u32 number : bundles) {
        if (std::find(parts.begin(), parts.end(), number) != parts.end()) continue;
        (std::to_wstring(number)[0] == digit ? sameDigit : otherDigit).push_back(number);
    }
    std::vector<u32> order;
    for (const auto* list : { &empty, &full, &sameDigit, &otherDigit })
        order.insert(order.end(), list->begin(), list->end());

    for (u32 number : order) {
        const std::wstring path = tracksDirectory + L"\\TRACKB" + std::to_wstring(number) + L".LZC";
        std::vector<u8> unpacked = UnpackTrackBundle(path);
        if (unpacked.empty()) continue;
        const ByteSpan sizes = TopLevelChunk(ByteSpan{ unpacked.data(), unpacked.size() }, kChunkStreamSizesU1);
        if (sizes.size < 8 || sizes.read<u32>(4) != stream_.Size()) continue;
        layoutUnpacked_ = std::move(unpacked);
        trackNumber_ = number;
        break;
    }
    if (layoutUnpacked_.empty()) {
        LOG_ERROR("Underground 1 region %S: no TRACKB<n>.LZC describes STREAM%S.BUN", region.c_str(),
                  region.c_str());
        stream_.Close();
        return false;
    }
    game_ = Game::Underground1;
    LOG_INFO("Underground 1 region %S opened with track %u (%zu bytes unpacked)", region.c_str(), trackNumber_,
             layoutUnpacked_.size());

    const ByteSpan layout = LayoutSpan();
    if (!table_.Parse(layout)) {
        Close();
        return false;
    }
    preculler_.Parse(layout, true);

    // Positions: the outline of each drivable section's zone (zone id =
    // section number); a detail section (<letter>11..19) sits on its
    // drivable one's. Shared sections (W, X, Y, Z...) stay unpositioned, as
    // the library they are.
    std::unordered_map<u32, Vec3> centres;
    for (const Preculler::Zone& zone : preculler_.Zones()) {
        Vec3 sum{};
        for (const Vec3& p : zone.ring) sum += p;
        centres[zone.id] = sum * (1.0f / (float)zone.ring.size());
    }
    for (size_t i = 0; i < table_.Sections().size(); ++i) {
        const u32 number = table_.Sections()[i].number;
        auto found = centres.find(number);
        if (found == centres.end() && number % 100 >= 11 && number % 100 <= 19) found = centres.find(number - 10);
        if (found != centres.end()) table_.SetPosition(i, found->second);
    }

    SplitTrackCollision();
    OpenGlobalPacks(tracksDirectory);
    raceGroups_.clear();

    region_ = region;
    sectionToLoaded_.assign(table_.Sections().size(), -1);
    return true;
}

// The track's collision is one list of polygons. The editor keeps collision
// per section, so each polygon goes to the drivable section whose zone holds
// its middle, or to the nearest zone's.
void World::SplitTrackCollision() {
    trackCollision_.clear();
    const ByteSpan records = TopLevelChunk(LayoutSpan(), kChunkTrackCollisionU1);
    std::vector<CollisionPolygon> polygons;
    ParseCollisionPolygons(records, polygons);
    if (polygons.empty()) return;

    std::unordered_set<u32> numbers;
    for (const Section& section : table_.Sections()) numbers.insert(section.number);
    const auto& zones = preculler_.Zones();

    size_t unplaced = 0;
    for (const CollisionPolygon& polygon : polygons) {
        float x = 0.0f, y = 0.0f;
        for (const Vec3& c : polygon.corners) { x += c.x * 0.25f; y += c.y * 0.25f; }
        int zone = preculler_.ZoneAt(x, y);
        if (zone < 0 || !numbers.count(zones[(size_t)zone].id)) {
            float best = 1e30f;
            zone = -1;
            for (size_t z = 0; z < zones.size(); ++z) {
                if (!numbers.count(zones[z].id)) continue;
                const float cx = (zones[z].boundsMin.x + zones[z].boundsMax.x) * 0.5f - x;
                const float cy = (zones[z].boundsMin.y + zones[z].boundsMax.y) * 0.5f - y;
                const float d = cx * cx + cy * cy;
                if (d < best) { best = d; zone = (int)z; }
            }
        }
        if (zone < 0) { ++unplaced; continue; }
        const u32 number = zones[(size_t)zone].id;
        CollisionPack& pack = trackCollision_[number];
        pack.sectionNumber = number;
        pack.polygons.push_back(polygon);
    }

    for (auto& [number, pack] : trackCollision_) {
        Aabb ground;
        for (const CollisionPolygon& polygon : pack.polygons)
            if (!polygon.barrier)
                for (const Vec3& c : polygon.corners) ground.Add(c);
        pack.bounds = ground;
        const float low  = ground.Valid() ? ground.min.z - CollisionPack::kBarrierBelow : -1.0f;
        const float high = ground.Valid() ? ground.max.z + CollisionPack::kBarrierAbove : 3.0f;
        for (const CollisionPolygon& polygon : pack.polygons)
            if (polygon.barrier)
                for (const Vec3& c : polygon.corners) {
                    pack.bounds.Add({ c.x, c.y, low });
                    pack.bounds.Add({ c.x, c.y, high });
                }
        pack.gridOrigin = { std::floor(pack.bounds.min.x / 32.0f) * 32.0f,
                            std::floor(pack.bounds.min.y / 32.0f) * 32.0f, 0.0f };
        pack.gridWidth  = (u16)std::ceil((pack.bounds.max.x - pack.gridOrigin.x) / 32.0f);
        pack.gridHeight = (u16)std::ceil((pack.bounds.max.y - pack.gridOrigin.y) / 32.0f);
    }
    LOG_INFO("Underground 1 collision: %zu polygons over %zu sections (%zu with no zone)", polygons.size(),
             trackCollision_.size(), unplaced);
}

void World::NameUnderground1Scenery(LoadedSection& section) const {
    for (SceneryInfo& info : section.scenery.infos)
        if (info.name.empty())
            if (const SolidObject* model = FindModel(info.solidHash)) info.name = model->name;
}

} // namespace nfs
