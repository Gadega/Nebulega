#include "Game/Render/RenderTexture.hpp"
#include "Game/System/GameAssets.hpp"
#include "Game/System/NebulaArena.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <nebula_game_api.h>
#include "Game/Util/Tunable.hpp"

extern "C" {
const NebulaHostServices* nebula_host(void);
__attribute__((noreturn)) void nebula_fatal(const char* format, ...);
}

namespace {
    bool toFile(const NebulaAssetEntry& rEntry, GameAssets::File* pFile) {
        pFile->mEntry = rEntry.index;
        pFile->mLength = rEntry.length;
        return true;
    }
}  // namespace

namespace GameAssets {
    s32 find(const char* pPath) {
        const NebulaHostServices* const host = nebula_host();
        NebulaAssetEntry entry;
        return host->asset_find(host->user, pPath, &entry) != 0 ? entry.index : -1;
    }

    s32 findGame(const char* pPath) {
        const NebulaHostServices* const host = nebula_host();
        NebulaAssetEntry entry;
        return host->asset_find_game(host->user, pPath, &entry) != 0 ? entry.index : -1;
    }

    bool open(const char* pPath, File* pFile) {
        const NebulaHostServices* const host = nebula_host();
        NebulaAssetEntry entry;
        return host->asset_find(host->user, pPath, &entry) != 0 && toFile(entry, pFile);
    }

    bool open(s32 entry, File* pFile) {
        const NebulaHostServices* const host = nebula_host();
        NebulaAssetEntry found;
        return host->asset_entry(host->user, entry, &found) != 0 && toFile(found, pFile);
    }

    bool folderEntry(const char* pPath, u32 index, FolderEntry* pEntry) {
        const NebulaHostServices* const host = nebula_host();
        NebulaAssetEntry folder;
        NebulaAssetEntry child;
        if (host->asset_find(host->user, pPath, &folder) == 0 || folder.folder == 0) {
            return false;
        }
        // The folder's own, then what mods add to it.
        if (host->asset_child(host->user, folder.index, index, &child) == 0 &&
            (index < folder.children || host->asset_added_child(host->user, pPath, index - folder.children, &child) == 0)) {
            return false;
        }

        pEntry->mEntry = child.index;
        pEntry->mIsFolder = child.folder != 0;
        pEntry->mName = child.name;
        return true;
    }

    const void* map(s32 entryNum) {
        const NebulaHostServices* const host = nebula_host();
        return host->asset_map(host->user, entryNum);
    }

    s32 read(const File* pFile, void* pDst, s32 size, s32 offset) {
        if (offset < 0 || size < 0 || static_cast< u64 >(offset) + static_cast< u64 >(size) > pFile->mLength) {
            nebula_fatal("read outside file %d (length %u): %d bytes at %d", pFile->mEntry, pFile->mLength, size, offset);
        }

        // An image read over is a new image.
        const uintptr_t at = reinterpret_cast< uintptr_t >(pDst);
        RenderTexture::forget(at, at + static_cast< uintptr_t >(size));
        const NebulaHostServices* const host = nebula_host();
        return host->asset_read(host->user, pFile->mEntry, static_cast< u64 >(offset), static_cast< u32 >(size), pDst);
    }

    // A file loaded whole is a view of the store from cMappedFrom bytes up: nearly all its pages stay as they are (a model's few
    // fixed-up pointers aside), so they cost no memory of the game's. The arena it was asked for decides when it goes.
    namespace {
        NEBULA_TUNABLE(u32, cMappedFrom, 0x2000);

        struct Mapped {
            void* mData;
            u32 mSize;
            NebulaArena* mArena;
            // NEBULA_LAZY_ARCHIVES: a folder kept as reserved addresses whose pages are read the first time a file in them is
            // asked for (ensure): a host with no file mapping (the PS3) then holds only what the game uses. Null otherwise.
            u8* mPages;
            s32 mEntry;
        };

        // A lazy folder's page: the host's commit unit (1 MB on the PS3).
        constexpr u32 cLazyPage = 1u << 20;
        // Folders this large and up are lazy. Archives the game mounts as resources (ResourceHolder) are read whole at once
        // anyway, and a small one would round up to whole pages: the big ones pay (JaiSeq, of which a song or two is read).
        NEBULA_TUNABLE(u32, cLazyFrom, 8u << 20);

        Mapped* sMapped;
        u32 sMappedCount;
        u32 sMappedMax;
        u32 sLastView;  // viewArena's last hit

        u32 lazyReserved(u32 size) {
            return (size + cLazyPage - 1u) & ~(cLazyPage - 1u);
        }

        void release(const Mapped& rMapped) {
            const NebulaHostServices* const host = nebula_host();
            const uintptr_t start = reinterpret_cast< uintptr_t >(rMapped.mData);
            RenderTexture::forget(start, start + rMapped.mSize);
            if (rMapped.mPages != nullptr) {
                host->memory_release(host->user, rMapped.mData, lazyReserved(rMapped.mSize));
                free(rMapped.mPages);
                return;
            }
            host->asset_unmap(host->user, rMapped.mData, rMapped.mSize);
        }

        void* reserveLazy(s32 entry, u32 size, u8** ppPages) {
#if NEBULA_LAZY_ARCHIVES
            const NebulaHostServices* const host = nebula_host();
            NebulaAssetEntry self;
            if (size < cLazyFrom || host->asset_entry(host->user, entry, &self) == 0 || self.folder == 0) {
                return nullptr;
            }
            void* const pData = host->memory_reserve(host->user, lazyReserved(size));
            if (pData == nullptr) {
                return nullptr;
            }
            *ppPages = static_cast< u8* >(calloc(lazyReserved(size) / cLazyPage, 1));
            if (*ppPages == nullptr) {
                host->memory_release(host->user, pData, lazyReserved(size));
                return nullptr;
            }
            return pData;
#else
            (void)entry, (void)size, (void)ppPages;
            return nullptr;
#endif
        }

        void* loadMapped(s32 entry, u32 size, NebulaArena* pArena) {
            const NebulaHostServices* const host = nebula_host();
            u8* pPages = nullptr;
            void* pData = reserveLazy(entry, size, &pPages);
            if (pData == nullptr) {
                pData = host->asset_map_private(host->user, entry);
            }
            if (pData != nullptr && sMappedCount == sMappedMax) {
                sMappedMax = sMappedMax != 0 ? sMappedMax * 2 : 512;
                sMapped = static_cast< Mapped* >(realloc(sMapped, sizeof(Mapped) * sMappedMax));
            }
            if (pData != nullptr) {
                Mapped& rMapped = sMapped[sMappedCount++];
                rMapped.mData = pData;
                rMapped.mSize = size;
                rMapped.mArena = pArena != nullptr ? pArena : NebulaArena::current();
                rMapped.mPages = pPages;
                rMapped.mEntry = entry;
            }
            return pData;
        }
    }  // namespace

    namespace {
        struct Held {
            u32 mHash;
            const char* mPath;
            AssetFolder* mFolder;
            NebulaArena* mArena;
            bool mGame;  // the game's own copy under a mod's
        };

        Held* sHeld;
        u32 sHeldCount;
        u32 sHeldMax;

        char lower(char c) {
            return c >= 'A' && c <= 'Z' ? static_cast< char >(c - 'A' + 'a') : c;
        }

        u32 hashPath(const char* pPath) {
            u32 hash = 2166136261u;
            for (; *pPath != '\0'; pPath++) {
                hash = (hash ^ static_cast< u8 >(lower(*pPath))) * 16777619u;
            }
            return hash;
        }

        bool isSamePath(const char* pA, const char* pB) {
            for (; *pA != '\0' && lower(*pA) == lower(*pB); pA++, pB++) {
            }
            return *pA == *pB;
        }
    }  // namespace

    NebulaArena* viewArena(const void* p) {
        // A model's images lie in one view: the last view found is tried first.
        const uintptr_t at = reinterpret_cast< uintptr_t >(p);
        const auto holds = [at](const Mapped& rMapped) {
            const uintptr_t start = reinterpret_cast< uintptr_t >(rMapped.mData);
            return at >= start && at - start < rMapped.mSize;
        };
        if (sLastView < sMappedCount && holds(sMapped[sLastView])) {
            return sMapped[sLastView].mArena;
        }
        for (u32 i = 0; i < sMappedCount; i++) {
            if (holds(sMapped[i])) {
                sLastView = i;
                return sMapped[i].mArena;
            }
        }
        return nullptr;
    }

    void ensure(const void* p, u32 size) {
        if (size == 0) {
            return;
        }
        const uintptr_t at = reinterpret_cast< uintptr_t >(p);
        for (u32 i = 0; i < sMappedCount; i++) {
            const Mapped& rMapped = sMapped[i];
            const uintptr_t start = reinterpret_cast< uintptr_t >(rMapped.mData);
            if (rMapped.mPages == nullptr || at < start || at - start >= rMapped.mSize) {
                continue;
            }
            const NebulaHostServices* const host = nebula_host();
            const u32 from = static_cast< u32 >(at - start) / cLazyPage;
            const u64 end = static_cast< u64 >(at - start) + size;
            const u32 to = static_cast< u32 >((end < rMapped.mSize ? end : rMapped.mSize) + cLazyPage - 1u) / cLazyPage;
            for (u32 page = from; page < to; page++) {
                if (rMapped.mPages[page] != 0) {
                    continue;
                }
                u8* const pPage = static_cast< u8* >(rMapped.mData) + static_cast< size_t >(page) * cLazyPage;
                const u32 offset = page * cLazyPage;
                const u32 bytes = rMapped.mSize - offset < cLazyPage ? rMapped.mSize - offset : cLazyPage;
                if (host->memory_commit(host->user, pPage, cLazyPage) == 0 ||
                    host->asset_read(host->user, rMapped.mEntry, offset, bytes, pPage) != static_cast< s32 >(bytes)) {
                    nebula_fatal("folder %d: its bytes at %u cannot be read in (out of memory?)", rMapped.mEntry, offset);
                }
                rMapped.mPages[page] = 1;
            }
            return;
        }
    }

    // For the host's memory report: each lazy folder's pages read in, of all.
    extern "C" void nebula_lazy_report(char* pOut, u32 size) {
        u32 used = 0;
        pOut[0] = '\0';
        for (u32 i = 0; i < sMappedCount && used + 48 < size; i++) {
            const Mapped& rMapped = sMapped[i];
            if (rMapped.mPages == nullptr) {
                continue;
            }
            const NebulaHostServices* const host = nebula_host();
            NebulaAssetEntry self;
            const char* pName = host->asset_entry(host->user, rMapped.mEntry, &self) != 0 ? self.name : "?";
            u32 in = 0;
            const u32 pages = lazyReserved(rMapped.mSize) / cLazyPage;
            for (u32 k = 0; k < pages; k++) {
                in += rMapped.mPages[k];
            }
            used += static_cast< u32 >(snprintf(pOut + used, size - used, "%s %u/%u ", pName, in, pages));
        }
    }

    void unloadArena(const NebulaArena* pArena) {
        for (u32 i = 0; i < sMappedCount;) {
            if (sMapped[i].mArena == pArena) {
                release(sMapped[i]);
                sMapped[i] = sMapped[--sMappedCount];
            } else {
                i++;
            }
        }
        for (u32 i = 0; i < sHeldCount;) {
            if (sHeld[i].mArena == pArena) {
                sHeld[i] = sHeld[--sHeldCount];
            } else {
                i++;
            }
        }
    }

    AssetFolder* findArchive(const char* pPath, NebulaArena** ppArena, bool game) {
        const u32 hash = hashPath(pPath);
        for (u32 i = 0; i < sHeldCount; i++) {
            if (sHeld[i].mHash == hash && sHeld[i].mGame == game && isSamePath(sHeld[i].mPath, pPath)) {
                if (ppArena != nullptr) {
                    *ppArena = sHeld[i].mArena;
                }
                return sHeld[i].mFolder;
            }
        }
        return nullptr;
    }

    void holdArchive(const char* pPath, AssetFolder* pFolder, NebulaArena* pArena, bool game) {
        if (sHeldCount == sHeldMax) {
            sHeldMax = sHeldMax != 0 ? sHeldMax * 2 : 256;
            sHeld = static_cast< Held* >(realloc(sHeld, sizeof(Held) * sHeldMax));
        }
        const u32 length = static_cast< u32 >(strlen(pPath));
        char* const pCopy = static_cast< char* >(NebulaArena::alloc(length + 1, 4, pArena));
        memcpy(pCopy, pPath, length + 1);
        sHeld[sHeldCount++] = {hashPath(pPath), pCopy, pFolder, pArena, game};
    }

    void* load(s32 entry, u8* pDst, u32 maxLength, NebulaArena* pArena, u32* pSize) {
        File file;
        if (!open(entry, &file)) {
            return nullptr;
        }

        if (pDst == nullptr && maxLength == 0 && file.mLength >= cMappedFrom) {
            void* const pMapped = loadMapped(entry, file.mLength, pArena);
            if (pMapped != nullptr) {
                if (pSize != nullptr) {
                    *pSize = file.mLength;
                }
                return pMapped;
            }
        }

        const u32 size = maxLength != 0 && maxLength < file.mLength ? maxLength : file.mLength;
        const bool allocated = pDst == nullptr;
        if (allocated) {
            pDst = static_cast< u8* >(NebulaArena::alloc(size + 1, 16, pArena));
            if (pDst == nullptr) {
                return nullptr;
            }
            pDst[size] = 0;
        }

        if (read(&file, pDst, static_cast< s32 >(size), 0) < 0) {
            nebula_fatal("file %d cannot be read: the game's content is damaged", entry);
        }

        if (pSize != nullptr) {
            *pSize = size;
        }

        return pDst;
    }

    void* load(const char* pPath, u8* pDst, u32 maxLength, NebulaArena* pArena, u32* pSize) {
        const s32 entry = find(pPath);
        return entry >= 0 ? load(entry, pDst, maxLength, pArena, pSize) : nullptr;
    }
}  // namespace GameAssets
