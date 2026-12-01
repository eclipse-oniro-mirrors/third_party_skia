/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Implementation of the crash-time paragraph state dump declared in
// ParagraphCrashDump.h (see that header for the rationale). Split out of
// ParagraphImpl.cpp: that file keeps only the one-line ParagraphScope
// markers at the public entry points and the run()/cluster()/block()
// prechecks; everything on the fatal path lives here.

#include "modules/skparagraph/src/ParagraphCrashDump.h"

#ifdef ENABLE_TEXT_ENHANCE

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "include/private/base/SkAssert.h"   // SkInstallFatalCollectionDump
#include "log.h"                             // LOGE
#include "modules/skparagraph/src/ParagraphImpl.h"

namespace skia {
namespace textlayout {

// ============================================================================
// OHOS: crash-time paragraph state dump (see ParagraphCrashDump.h).
//
// sk_collection_check_bounds (SkAssert.h) traps the process on any
// SkTArray/SkSpan index OOB without printing anything in release builds.
// The hook installed below (SkInstallFatalCollectionDump) lets skparagraph
// dump the state of the paragraph being processed right before the trap, so
// hilog around the crash carries enough data to reproduce the failure:
// text digest, run/cluster/block tables, counts and state-machine phase.
//
// Constraints for this code (fatal path, process about to die):
//  - re-entrancy suppressed (a second trap while dumping must not recurse);
//  - only fixed stack buffers + snprintf are used (no ostringstream /
//    std::string, nothing that depends on further allocation);
//  - reads of paragraph data are best effort: if the data itself is corrupt
//    the dump may die too, which is acceptable (faultlogger still captures
//    the original SIGILL stack).
// ============================================================================
namespace crashdump {

namespace {

// Paragraph currently being processed on this thread. Written by
// ParagraphScope on every public entry point; read only on the fatal path.
ParagraphImpl*& CurrentParagraph() {
    thread_local ParagraphImpl* current = nullptr;
    return current;
}

const char*& CurrentPhase() {
    thread_local const char* phase = nullptr;
    return phase;
}

// Last paragraph that entered a scope on any thread. Best-effort fallback
// when the trapping thread has no active scope (e.g. a TextLine handed out
// by GetTextLines() and used directly by the caller).
std::atomic<ParagraphImpl*>& LastActiveParagraph() {
    static std::atomic<ParagraphImpl*> last{nullptr};
    return last;
}

// Re-entrancy guard: the dump itself walks collections, so a second fatal
// error during the dump must not recurse. Intentionally never reset: the
// caller traps right after the dump, and any bounds failure raised by the
// dump itself must not produce a second dump.
std::atomic<bool>& Dumping() {
    static std::atomic<bool> dumping{false};
    return dumping;
}

constexpr size_t kTextPreviewBytes = 48;    // escaped text preview length
constexpr size_t kTextDigestBytes = 4096;   // digest window (whole short texts)
constexpr int kMaxDumpedRuns = 16;          // run table cap
constexpr int kMaxDumpedBlocks = 16;        // block table cap
constexpr int kMaxDumpedLines = 8;          // line table cap
constexpr int kMaxDumpedTailClusters = 4;   // last clusters (runIndex source)
constexpr size_t kLineSize = 512;           // one dump line, hilog-safe

const char* StateName(InternalState state) {
    switch (state) {
        case kUnknown:    return "Unknown";
        case kIndexed:    return "Indexed";
        case kShaped:     return "Shaped";
        case kLineBroken: return "LineBroken";
        case kFormatted:  return "Formatted";
        case kDrawn:      return "Drawn";
        default:          return "Invalid";
    }
}

// FNV-1a over (at most) the first kTextDigestBytes bytes: correlates dumps
// of the same text without printing it in full (privacy: raw text is only
// shown as the short escaped preview above).
uint32_t TextDigest(const char* text, size_t length) {
    uint32_t hash = 2166136261u;
    size_t limit = length < kTextDigestBytes ? length : kTextDigestBytes;
    for (size_t i = 0; i < limit; ++i) {
        hash = (hash ^ static_cast<uint32_t>(static_cast<unsigned char>(text[i]))) * 16777619u;
    }
    return hash;
}

// Escapes the first kTextPreviewBytes bytes of text into out (NUL
// terminated). Returns the number of bytes written (excluding the NUL).
size_t EscapeTextPreview(const char* text, size_t length, char* out, size_t outSize) {
    size_t written = 0;
    size_t limit = length < kTextPreviewBytes ? length : kTextPreviewBytes;
    for (size_t i = 0; i < limit; ++i) {
        char c = text[i];
        char seq[8];
        size_t seqLen = 0;
        switch (c) {
            case '\n': seq[0] = '\\'; seq[1] = 'n'; seqLen = 2; break;
            case '\r': seq[0] = '\\'; seq[1] = 'r'; seqLen = 2; break;
            case '\t': seq[0] = '\\'; seq[1] = 't'; seqLen = 2; break;
            case '\\': seq[0] = '\\'; seq[1] = '\\'; seqLen = 2; break;
            case '"':  seq[0] = '\\'; seq[1] = '"'; seqLen = 2; break;
            default:
                if (c >= 0x20 && static_cast<unsigned char>(c) < 0x7F) {
                    seq[0] = c;
                    seqLen = 1;
                } else {
                    (void)snprintf(seq, sizeof(seq), "\\x%02X",
                                   static_cast<unsigned>(static_cast<unsigned char>(c)));
                    seqLen = 4;
                }
                break;
        }
        if (written + seqLen + 4 > outSize) {  // keep room for "..." + NUL
            break;
        }
        for (size_t j = 0; j < seqLen; ++j) {
            out[written++] = seq[j];
        }
    }
    if (length > limit) {
        out[written++] = '.';
        out[written++] = '.';
        out[written++] = '.';
    }
    out[written] = '\0';
    return written;
}

// One dump line, two channels: hilog (ERROR level, tag "Text", persisted by
// DFX) and stderr (for local debugging).
void Emit(const char* line) {
    LOGE("%{public}s", line);
    (void)fprintf(stderr, "%s\n", line);
    (void)fflush(stderr);
}

// The dump itself. Only public/internal getters of ParagraphImpl are used,
// and every loop is bounded, so a healthy paragraph produces a bounded,
// deterministic report (a corrupted one may crash inside; acceptable, see
// the block comment above).
void DumpParagraph(ParagraphImpl& paragraph) {
    char line[kLineSize];

    const auto text = paragraph.text();
    char preview[kTextPreviewBytes * 4 + 4];
    (void)EscapeTextPreview(text.data(), text.size(), preview, sizeof(preview));
    (void)snprintf(line, sizeof(line),
                   "[TextCrash] paragraph=%p state=%s textLen=%zu digest=0x%08x preview=\"%s\"",
                   static_cast<const void*>(&paragraph), StateName(paragraph.state()),
                   text.size(), TextDigest(text.data(), text.size()), preview);
    Emit(line);

    const auto& style = paragraph.paragraphStyle();
    (void)snprintf(line, sizeof(line),
                   "[TextCrash] style: maxLines=%zu ellipsisLen=%zu align=%d layoutRawWidth=%.1f",
                   style.getMaxLines(), style.getEllipsis().size(),
                   static_cast<int>(style.getTextAlign()), paragraph.getLayoutRawWidth());
    Emit(line);

    // The non-const internal accessors below are intentional: they are the
    // only public way to reach these tables from outside the class.
    auto runs = paragraph.runs();
    auto blocks = paragraph.styles();
    auto clusters = paragraph.clusters();
    auto placeholders = paragraph.placeholders();
    auto& lines = paragraph.lines();
    (void)snprintf(line, sizeof(line),
                   "[TextCrash] counts: runs=%zu clusters=%zu blocks=%zu placeholders=%zu "
                   "lines=%d lineNumber=%zu",
                   runs.size(), clusters.size(), blocks.size(), placeholders.size(),
                   lines.size(), paragraph.lineNumber());
    Emit(line);

    // Run table: text/cluster ranges reveal a runIndex that fell off the end
    // (e.g. a stale cluster->runIndex after fRuns was rebuilt).
    for (size_t i = 0; i < runs.size() && i < static_cast<size_t>(kMaxDumpedRuns); ++i) {
        const Run& run = runs[i];
        (void)snprintf(line, sizeof(line),
                       "[TextCrash] run[%zu/%zu]: text[%zu-%zu) cluster[%zu-%zu) glyphs=%zu "
                       "ltr=%d placeholder=%d ellipsis=%d",
                       i, runs.size(),
                       run.textRange().start, run.textRange().end,
                       run.clusterRange().start, run.clusterRange().end,
                       run.size(), static_cast<int>(run.leftToRight()),
                       static_cast<int>(run.isPlaceholder()), static_cast<int>(run.isEllipsis()));
        Emit(line);
    }
    if (runs.size() > static_cast<size_t>(kMaxDumpedRuns)) {
        (void)snprintf(line, sizeof(line), "[TextCrash] ... %zu more runs truncated",
                       runs.size() - static_cast<size_t>(kMaxDumpedRuns));
        Emit(line);
    }

    // Block table: block ranges beyond textLen are a classic root cause for
    // downstream index confusion.
    for (size_t i = 0; i < blocks.size() && i < static_cast<size_t>(kMaxDumpedBlocks); ++i) {
        const Block& block = blocks[i];
        (void)snprintf(line, sizeof(line),
                       "[TextCrash] blk[%zu/%zu]: text[%zu-%zu) fontSize=%.1f weight=%d",
                       i, blocks.size(), block.fRange.start, block.fRange.end,
                       block.fStyle.getFontSize(),
                       static_cast<int>(block.fStyle.getFontStyle().GetWeight()));
        Emit(line);
    }
    if (blocks.size() > static_cast<size_t>(kMaxDumpedBlocks)) {
        (void)snprintf(line, sizeof(line), "[TextCrash] ... %zu more blocks truncated",
                       blocks.size() - static_cast<size_t>(kMaxDumpedBlocks));
        Emit(line);
    }

    // Line table: the run index range each line believes it owns.
    for (int i = 0; i < lines.size() && i < kMaxDumpedLines; ++i) {
        auto lineRuns = lines[i].getLineAllRuns();
        if (lineRuns.empty()) {
            (void)snprintf(line, sizeof(line), "[TextCrash] line[%d/%d]: no runs",
                           i, lines.size());
        } else {
            (void)snprintf(line, sizeof(line), "[TextCrash] line[%d/%d]: runs[%zu-%zu] runCount=%d",
                           i, lines.size(), lineRuns.front(), lineRuns.back(), lineRuns.size());
        }
        Emit(line);
    }
    if (lines.size() > kMaxDumpedLines) {
        (void)snprintf(line, sizeof(line), "[TextCrash] ... %d more lines truncated",
                       lines.size() - kMaxDumpedLines);
        Emit(line);
    }

    // Tail clusters: runByCluster() reaches run() through cluster->runIndex,
    // so the last clusters are the most likely source of a bad index.
    if (!clusters.empty()) {
        size_t from = clusters.size() > static_cast<size_t>(kMaxDumpedTailClusters)
                            ? clusters.size() - static_cast<size_t>(kMaxDumpedTailClusters)
                            : 0;
        for (size_t i = from; i < clusters.size(); ++i) {
            const Cluster& cluster = clusters[i];
            (void)snprintf(line, sizeof(line),
                           "[TextCrash] cluster[%zu/%zu]: text[%zu-%zu) run=%zu",
                           i, clusters.size(),
                           cluster.textRange().start, cluster.textRange().end,
                           cluster.runIndex());
            Emit(line);
        }
    }
}

}  // namespace

void ReportFatalBounds(const char* where, size_t index, size_t size,
                       ParagraphImpl* paragraph) {
    if (Dumping().exchange(true)) {
        // A dump is already in flight: the original report wins, and the
        // trap that follows ends the process anyway.
        return;
    }

    char line[kLineSize];
    (void)snprintf(line, sizeof(line),
                   "[TextCrash] fatal out-of-bounds access in %s: index(%zu) >= size(%zu)",
                   where != nullptr ? where : "?", index, size);
    Emit(line);

    ParagraphImpl* paragraphToDump = paragraph;
    if (paragraphToDump == nullptr) {
        paragraphToDump = CurrentParagraph();
        if (paragraphToDump != nullptr) {
            const char* phase = CurrentPhase();
            (void)snprintf(line, sizeof(line),
                           "[TextCrash] active scope: phase=%s paragraph=%p",
                           phase != nullptr ? phase : "?",
                           static_cast<const void*>(paragraphToDump));
            Emit(line);
        }
    }
    if (paragraphToDump == nullptr) {
        paragraphToDump = LastActiveParagraph().load(std::memory_order_relaxed);
        if (paragraphToDump != nullptr) {
            Emit("[TextCrash] no scope on this thread, dumping last active paragraph (best effort)");
        }
    }
    if (paragraphToDump == nullptr) {
        Emit("[TextCrash] no paragraph context available for this crash");
        return;
    }

    DumpParagraph(*paragraphToDump);
}

void OnFatalCollectionBounds(size_t index, size_t size) {
    ReportFatalBounds("sk_collection_check_bounds", index, size, nullptr);
}

ParagraphScope::ParagraphScope(ParagraphImpl* paragraph, const char* phase)
    : fPrev(CurrentParagraph()), fPrevPhase(CurrentPhase()) {
    CurrentParagraph() = paragraph;
    CurrentPhase() = phase;
    if (paragraph != nullptr) {
        LastActiveParagraph().store(paragraph, std::memory_order_relaxed);
    }
}

ParagraphScope::~ParagraphScope() {
    CurrentParagraph() = fPrev;
    CurrentPhase() = fPrevPhase;
}

}  // namespace crashdump

namespace {
// Installs the skparagraph fatal dump into core skia at library load time.
// The hook storage (SkMemory_malloc.cpp) is zero-initialized before any
// dynamic initializer runs, so this write is safe in any static-init order.
[[maybe_unused]] const bool gParagraphCrashDumpHookInstalled = [] {
    SkInstallFatalCollectionDump(&crashdump::OnFatalCollectionBounds);
    return true;
}();
}  // namespace

}  // namespace textlayout
}  // namespace skia

#endif  // ENABLE_TEXT_ENHANCE
