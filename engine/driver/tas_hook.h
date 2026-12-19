#pragma once
// ============================================================================
//  MHW:I 15.23 TAS Core — Quiescence-Safe Atomic Detour Installer
//  - Strict prologue verification before patching
//  - Atomic 8B-CAS (5..8B) / 16B-CAS (up to 15B) code patching
//  - +/-2GB near-page relay + RIP-relative x64 prologue relocation
//  - Naturally 8B-aligned relay pointer for lock-free leak-safe unload redirect
//  - Per-hook atomic in-flight counter & quiescence drain on hot-reload unload
// ============================================================================
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace tas {

struct HookSpec {
    const char*   name;
    std::uint32_t rva;
    std::uint8_t  patchLen;     // Exact clean instruction boundary length (5..15)
    std::uint8_t  prologue[16]; // First `patchLen` bytes verified against target
};

class AtomicDetour {
public:
    AtomicDetour() noexcept = default;
    ~AtomicDetour() noexcept = default;

    AtomicDetour(const AtomicDetour&)            = delete;
    AtomicDetour& operator=(const AtomicDetour&) = delete;

    // Verifies `expectedPrologue[0..patchLen)` at `site` (or chains cleanly over an
    // existing canonical/executable `E9 rel32` / `FF 25 [rip+disp32]` detour when
    // `allowChain == true`), builds a relocated trampoline + +/-2GB relay stub, and
    // atomically patches `site` via 8B/16B CAS.
    // When chaining, ONLY the first 5 bytes are patched/restored (bytes [5..] stay verbatim).
    bool Install(std::uintptr_t      site,
                 const std::uint8_t* expectedPrologue,
                 std::size_t         patchLen,
                 const void*         detourFn,
                 char*               errBuf = nullptr,
                 std::size_t         errCap = 0U,
                 bool                allowChain = true) noexcept;

    // Atomically restores original bytes at `site`, sets shuttingDown, drains
    // in-flight callers (up to `maxDrainMs`), and frees the trampoline page if
    // both unpatch and drain succeed. Otherwise atomically redirects the relay
    // pointer directly to the original trampoline, retains the page, and (if
    // drain timed out) pins this module so FreeLibrary never unmaps an active
    // call stack. Returns true iff BOTH unpatch AND drain succeeded cleanly.
    bool Uninstall(std::uint32_t maxDrainMs = 500U) noexcept;

    bool           IsInstalled()         const noexcept { return installed_.load(std::memory_order_acquire); }
    bool           IsShuttingDown()      const noexcept { return shuttingDown_.load(std::memory_order_acquire); }
    bool           WasChained()          const noexcept { return chained_.load(std::memory_order_acquire); }
    bool           LastUninstallPinned() const noexcept { return lastUninstallPinned_.load(std::memory_order_acquire); }
    std::uintptr_t ChainedTarget()  const noexcept { return chainedTarget_; }
    std::uintptr_t RelayAddr()      const noexcept { return slotAddr_; }
    void*               OriginalPtr()   const noexcept { return origTramp_.load(std::memory_order_acquire); }
    std::uintptr_t      Site()          const noexcept { return site_; }
    std::uint32_t       InFlightCount() const noexcept { return inFlight_.load(std::memory_order_acquire); }
    const std::uint8_t* OriginalBytes() const noexcept { return origBytes_; }
    std::size_t         PatchLen()      const noexcept { return patchLen_; }

    // Live site inspection helpers for Hook #0 liveness watchdog & diagnostics
    bool           MatchesInstalledPatchAtSite() const noexcept;
    bool           ReadLiveSiteBytes(std::uint8_t outBytes[8], std::size_t& outLen) const noexcept;

    template <typename FnPtr>
    FnPtr Original() const noexcept {
        return reinterpret_cast<FnPtr>(origTramp_.load(std::memory_order_acquire));
    }

    class ScopedCall {
    public:
        explicit ScopedCall(AtomicDetour& d) noexcept : d_(d) {
            d_.inFlight_.fetch_add(1U, std::memory_order_acq_rel);
        }
        ~ScopedCall() noexcept {
            d_.inFlight_.fetch_sub(1U, std::memory_order_acq_rel);
        }
        ScopedCall(const ScopedCall&)            = delete;
        ScopedCall& operator=(const ScopedCall&) = delete;

    private:
        AtomicDetour& d_;
    };

private:
    std::atomic<bool>          installed_{ false };
    std::atomic<bool>          shuttingDown_{ false };
    std::atomic<bool>          chained_{ false };
    std::atomic<bool>          lastUninstallPinned_{ false };
    std::atomic<std::uint32_t> inFlight_{ 0U };
    std::atomic<void*>         origTramp_{ nullptr };
    std::uintptr_t             site_          = 0U;
    std::uintptr_t             slotAddr_      = 0U;
    std::uintptr_t             chainedTarget_ = 0U;
    std::size_t                patchLen_      = 0U;
    std::uint32_t              arenaIdx_      = 0xFFFFFFFFU;
    std::uint32_t              slotIdx_       = 0xFFFFFFFFU;
    std::uint8_t               origBytes_[16]{};
    std::uint8_t               patchBytes_[16]{};
};

// Pre-reserves a single 128KB (32 x isolated 4KB W^X pages) arena inside the common
// +/-2GB rel32 intersection of `[minSite, maxSite]`, guaranteeing all hooks in that
// range share one 128KB VA reservation (even on late hot-reload near 0x1C0000000).
// Returns the reserved arena base address (or 0 on failure).
std::uintptr_t ReserveHookArena(std::uintptr_t minSite, std::uintptr_t maxSite) noexcept;

// Relocates `srcLen` bytes of x64 instructions starting at `srcAddr` into `dstBuf`
// (executing at `dstAddr`). Rewrites RIP-relative ModRM disp32 (`[rip + disp32]`),
// `E8`/`E9` rel32, `0F 8x` Jcc rel32, and `EB`/`7x` rel8 jumps.
// Returns total bytes written into `dstBuf` on success, or 0 on error.
std::size_t RelocatePrologueX64(std::uintptr_t      srcAddr,
                                const std::uint8_t* srcBytes,
                                std::size_t         srcLen,
                                std::uintptr_t      dstAddr,
                                std::uint8_t*       dstBuf,
                                std::size_t         dstCap) noexcept;

} // namespace tas
