// Copyright 2019 Google LLC.
#include "include/core/SkCanvas.h"
#include "include/core/SkFontMetrics.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPath.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkSpan.h"
#include "include/core/SkTypeface.h"
#include "include/private/base/SkTFitsIn.h"
#include "include/private/base/SkTo.h"
#include "modules/skparagraph/include/Metrics.h"
#include "modules/skparagraph/include/Paragraph.h"
#include "modules/skparagraph/include/ParagraphPainter.h"
#include "modules/skparagraph/include/ParagraphStyle.h"
#include "modules/skparagraph/include/TextStyle.h"
#include "modules/skparagraph/src/OneLineShaper.h"
#include "modules/skparagraph/src/ParagraphImpl.h"
#include "modules/skparagraph/src/ParagraphPainterImpl.h"
#include "modules/skparagraph/src/Run.h"
#include "modules/skparagraph/src/TextLine.h"
#include "modules/skparagraph/src/TextWrapper.h"
#include "modules/skunicode/include/SkUnicode.h"
#include "src/base/SkUTF.h"
#include "src/core/SkTextBlobPriv.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <utility>

#ifdef ENABLE_TEXT_ENHANCE
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "include/private/base/SkAssert.h"
#include "modules/skparagraph/src/ParagraphCrashDump.h"
#include "trace.h"
#include "log.h"
#include "include/TextGlobalConfig.h"
#include "modules/skparagraph/src/TextLineBaseImpl.h"
#include "TextParameter.h"
#endif

using namespace skia_private;

namespace skia {
namespace textlayout {

namespace {
#ifdef ENABLE_TEXT_ENHANCE
constexpr ParagraphPainter::PaintID INVALID_PAINT_ID = -1;
constexpr int FEATURE_NAME_INDEX_TWO = 2;
constexpr int FEATURE_NAME_INDEX_THREE = 3;
constexpr float DEFAULT_FONT_TOP_PADDING_RATION = 0.128f;
constexpr float DEFAULT_FONT_BOTTOM_PADDING_RATION = 0.027f;
constexpr float TOP_PADDING_SCALE_RATION = 2.0f;
constexpr float BOTTOM_PADDING_SCALE_RATION = 4.0f;
const float ORPHAN_APPLICABLE_WIDTH_RATIO = 0.5;
// Line index from which to consider lines as "balanced" (avoiding optimization)
const int BALANCED_LINE_START_INDEX = 2;
// Maximum width ratio difference to consider lines as balanced (0.5%)
const float ORPHAN_BALANCED_LINE_WIDTH_RATIO = 0.005;
#endif

SkScalar littleRound(SkScalar a) {
    // This rounding is done to match Flutter tests. Must be removed..
    auto val = std::fabs(a);
    if (val < 10000) {
        return SkScalarRoundToScalar(a * 100.0)/100.0;
    } else if (val < 100000) {
        return SkScalarRoundToScalar(a * 10.0)/10.0;
    } else {
        return SkScalarFloorToScalar(a);
    }
}
}  // namespace

#ifdef ENABLE_TEXT_ENHANCE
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
#endif  // ENABLE_TEXT_ENHANCE

TextRange operator*(const TextRange& a, const TextRange& b) {
    if (a.start == b.start && a.end == b.end) return a;
    auto begin = std::max(a.start, b.start);
    auto end = std::min(a.end, b.end);
    return end > begin ? TextRange(begin, end) : EMPTY_TEXT;
}

#ifdef ENABLE_TEXT_ENHANCE
TextRange textRangeMergeBtoA(const TextRange& a, const TextRange& b) {
    if (a.width() <= 0 || b.width() <= 0 || a.end < b.start || a.start > b.end) {
        return a;
    }

    return TextRange(std::min(a.start, b.start), std::max(a.end, b.end));
}

/**
 * Get the intersection of two ranges.
 */
SkRange<size_t> intersection(const SkRange<size_t>& a, const SkRange<size_t>& b) {
    if (a.start == b.start && a.end == b.end) {
        return a;
    }
    auto begin = std::max(a.start, b.start);
    auto end = std::min(a.end, b.end);
    return begin < end ? SkRange<size_t>(begin, end) : EMPTY_RANGE;
}

std::vector<SkUnichar> ParagraphImpl::convertUtf8ToUnicode(const SkString& utf8)
{
    fUnicodeIndexForUTF8Index.clear();
    std::vector<SkUnichar> result;
    auto p = utf8.c_str();
    auto end = p + utf8.size();
    while (p < end) {
        auto tmp = p;
        auto unichar = SkUTF::NextUTF8(&p, end);
        for (auto i = 0; i < p - tmp; ++i) {
            fUnicodeIndexForUTF8Index.emplace_back(result.size());
        }
        result.emplace_back(unichar);
    }
    fUnicodeIndexForUTF8Index.emplace_back(result.size());
    return result;
}

bool ParagraphImpl::needCreateOneLineMiddleEllipsis()
{
    if (fParagraphStyle.getMaxLines() == 1 && fParagraphStyle.getEllipsisMod() == EllipsisModal::MIDDLE &&
        fParagraphStyle.ellipsized()) {
        return true;
    }
    return false;
}

Placeholder* ParagraphImpl::getPlaceholderByIndex(size_t placeholderIndex)
{
    if (fPlaceholders.size() <= placeholderIndex) {
        LOGE("Failed to get placeholder");
        return nullptr;
    }
    return &fPlaceholders[placeholderIndex];
}

bool ParagraphImpl::IsPlaceholderAlignedFollowParagraph(size_t placeholderIndex)
{
    Placeholder* placeholder = getPlaceholderByIndex(placeholderIndex);
    if (placeholder == nullptr) {
        return false;
    }
    return placeholder->fStyle.fAlignment == PlaceholderAlignment::kFollow;
}

bool ParagraphImpl::setPlaceholderAlignment(size_t placeholderIndex, PlaceholderAlignment alignment)
{
    Placeholder* placeholder = getPlaceholderByIndex(placeholderIndex);
    if (placeholder == nullptr) {
        return false;
    }
    placeholder->fStyle.fAlignment = alignment;
    return true;
}


Block& ParagraphImpl::getBlockByRun(const Run& run)
{
    TextRange textRange = run.textRange();
    BlockRange blocksRange = findAllBlocks(textRange);
    return block(blocksRange.start);
}
#endif

Paragraph::Paragraph(ParagraphStyle style, sk_sp<FontCollection> fonts)
            : fFontCollection(std::move(fonts))
            , fParagraphStyle(std::move(style))
            , fAlphabeticBaseline(0)
            , fIdeographicBaseline(0)
            , fHeight(0)
            , fWidth(0)
            , fMaxIntrinsicWidth(0)
            , fMinIntrinsicWidth(0)
            , fLongestLine(0)
#ifdef ENABLE_TEXT_ENHANCE
            , fLongestLineWithIndent(0)
#endif
            , fExceededMaxLines(0)
{
    SkASSERT(fFontCollection);
}

ParagraphImpl::ParagraphImpl(const SkString& text,
                             ParagraphStyle style,
                             TArray<Block, true> blocks,
                             TArray<Placeholder, true> placeholders,
                             sk_sp<FontCollection> fonts,
                             sk_sp<SkUnicode> unicode)
        : Paragraph(std::move(style), std::move(fonts))
        , fTextStyles(std::move(blocks))
        , fPlaceholders(std::move(placeholders))
        , fText(text)
        , fState(kUnknown)
        , fUnresolvedGlyphs(0)
        , fPicture(nullptr)
        , fStrutMetrics(false)
        , fOldWidth(0)
        , fOldHeight(0)
        , fUnicode(std::move(unicode))
        , fHasLineBreaks(false)
        , fHasWhitespacesInside(false)
        , fTrailingSpaces(0)
{
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "build");
#endif
    SkASSERT(fUnicode);
#ifdef ENABLE_TEXT_ENHANCE
    this->detectTabCharacter();
#endif
}

ParagraphImpl::ParagraphImpl(const std::u16string& utf16text,
                             ParagraphStyle style,
                             TArray<Block, true> blocks,
                             TArray<Placeholder, true> placeholders,
                             sk_sp<FontCollection> fonts,
                             sk_sp<SkUnicode> unicode)
        : ParagraphImpl(SkString(),
                        std::move(style),
                        std::move(blocks),
                        std::move(placeholders),
                        std::move(fonts),
                        std::move(unicode))
{
    SkASSERT(fUnicode);
    fText =  SkUnicode::convertUtf16ToUtf8(utf16text);
#ifdef ENABLE_TEXT_ENHANCE
    this->detectTabCharacter();
#endif
}

ParagraphImpl::~ParagraphImpl() = default;

int32_t ParagraphImpl::unresolvedGlyphs() {
    if (fState < kShaped) {
        return -1;
    }

    return fUnresolvedGlyphs;
}

#ifdef ENABLE_TEXT_ENHANCE
bool ParagraphImpl::GetLineFontMetrics(const size_t lineNumber, size_t& charNumber,
    std::vector<RSFontMetrics>& fontMetrics) {
    crashdump::ParagraphScope crashScope(this, "GetLineFontMetrics");
    if (lineNumber > fLines.size() || !lineNumber ||
        !fLines[lineNumber - 1].getLineAllRuns().size()) {
        return false;
    }

    size_t textRange = 0;
    size_t lineCharCount = fLines[lineNumber - 1].clusters().end -
        fLines[lineNumber - 1].clusters().start;

    for (auto& runIndex : fLines[lineNumber - 1].getLineAllRuns()) {
        Run& targetRun = this->run(runIndex);
        size_t runClock = 0;
        size_t currentRunCharNumber = targetRun.clusterRange().end -
            targetRun.clusterRange().start;
        for (;textRange < lineCharCount; textRange++) {
            if (++runClock > currentRunCharNumber) {
                break;
            }
            RSFontMetrics newFontMetrics;
            targetRun.fFont.GetMetrics(&newFontMetrics);
            auto decompressFont = targetRun.fFont;
            scaleFontWithCompressionConfig(decompressFont, ScaleOP::DECOMPRESS);
            metricsIncludeFontPadding(&newFontMetrics, decompressFont);
            fontMetrics.emplace_back(newFontMetrics);
        }
    }

    charNumber = lineCharCount;
    return true;
}
#endif

std::unordered_set<SkUnichar> ParagraphImpl::unresolvedCodepoints() {
    return fUnresolvedCodepoints;
}

void ParagraphImpl::addUnresolvedCodepoints(TextRange textRange) {
    fUnicode->forEachCodepoint(
        &fText[textRange.start], textRange.width(),
        [&](SkUnichar unichar, int32_t start, int32_t end, int32_t count) {
            fUnresolvedCodepoints.emplace(unichar);
        }
    );
}

#ifdef ENABLE_TEXT_ENHANCE
TextRange ParagraphImpl::resetRangeWithDeletedRange(const TextRange& sourceRange,
    const TextRange& deletedRange, const size_t& ellSize)
{
    if (sourceRange.end <= deletedRange.start) {
        return sourceRange;
    }
    auto changeSize = ellSize - deletedRange.width();

    if (sourceRange.start >= deletedRange.end) {
        return TextRange(sourceRange.start + changeSize, sourceRange.end + changeSize);
    }

    TextRange target;
    target.start = sourceRange.start <= deletedRange.start ? sourceRange.start : deletedRange.start + ellSize;
    target.end = sourceRange.end <= deletedRange.end ? deletedRange.start + ellSize : sourceRange.end + changeSize;
    return target.start <= target.end ? target : EMPTY_RANGE;
}

void ParagraphImpl::resetTextStyleRange(const TextRange& deletedRange)
{
    auto tmpTextStyle = fTextStyles;
    fTextStyles.clear();
    for (auto fs : tmpTextStyle) {
        auto newTextRange = resetRangeWithDeletedRange(fs.fRange, deletedRange, this->getEllipsis().size());
        LOGD("ParagraphImpl::resetTextStyleRange old = [%{public}lu,%{public}lu), new = [%{public}lu,%{public}lu)",
            static_cast<unsigned long>(fs.fRange.start), static_cast<unsigned long>(fs.fRange.end),
            static_cast<unsigned long>(newTextRange.start), static_cast<unsigned long>(newTextRange.end));
        if (newTextRange.width() == 0) {
            continue;
        }
        fs.fRange = newTextRange;
        fTextStyles.emplace_back(fs);
    }
}

void ParagraphImpl::resetPlaceholderRange(const TextRange& deletedRange)
{
    // reset fRange && fTextBefore && fBlockBefore
    auto ellSize = this->getEllipsis().size();
    auto tmpPlaceholders = fPlaceholders;
    fPlaceholders.clear();
    for (auto ph : tmpPlaceholders) {
        auto newTextRange = resetRangeWithDeletedRange(ph.fRange, deletedRange, ellSize);
        LOGD("ParagraphImpl::resetPlaceholderRange old = [%{public}lu,%{public}lu), new = [%{public}lu,%{public}lu)",
            static_cast<unsigned long>(ph.fRange.start), static_cast<unsigned long>(ph.fRange.end),
            static_cast<unsigned long>(newTextRange.start), static_cast<unsigned long>(newTextRange.end));
        if (newTextRange.empty()) {
            continue;
        }
        ph.fRange = newTextRange;
        newTextRange = ph.fTextBefore;
        newTextRange.start = fPlaceholders.empty() ? 0 : fPlaceholders.back().fRange.end;
        if (newTextRange.end > deletedRange.start) {
            newTextRange.end = newTextRange.end <= deletedRange.end ?
                deletedRange.start + ellSize : newTextRange.end + ellSize - deletedRange.width();
        }
        ph.fTextBefore = newTextRange;
        fPlaceholders.emplace_back(ph);
    }
}

void ParagraphImpl::setIntrinsicSize(SkScalar maxIntrinsicWidth, SkScalar minIntrinsicWidth,
    SkScalar alphabeticBaseline, SkScalar ideographicBaseline, bool exceededMaxLines)
{
    fMaxIntrinsicWidth = maxIntrinsicWidth;
    fMinIntrinsicWidth = minIntrinsicWidth;
    fAlphabeticBaseline = alphabeticBaseline;
    fIdeographicBaseline = ideographicBaseline;
    fExceededMaxLines = exceededMaxLines;
    if ((paragraphStyle().getEllipsisMod() == EllipsisModal::MULTILINE_HEAD ||
        paragraphStyle().getEllipsisMod() == EllipsisModal::MULTILINE_MIDDLE) && fLines.size() > 0) {
        if (fLines[fLines.size() - 1].ellipsis() != nullptr) {
            fExceededMaxLines = true;
        }
    }
}

void ParagraphImpl::getIntrinsicSize(SkScalar& maxIntrinsicWidth, SkScalar& minIntrinsicWidth,
    SkScalar& alphabeticBaseline, SkScalar& ideographicBaseline, bool& exceededMaxLines)
{
    maxIntrinsicWidth = fMaxIntrinsicWidth;
    minIntrinsicWidth = fMinIntrinsicWidth;
    alphabeticBaseline = fAlphabeticBaseline ;
    ideographicBaseline = fIdeographicBaseline;
    exceededMaxLines = fExceededMaxLines;
}
#endif

void ParagraphImpl::layout(SkScalar rawWidth) {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
    crashdump::ParagraphScope crashScope(this, "layout");
    if (fUseLayoutConstraints) {
        rawWidth = fConstraintsWidth;
    }
    fLineNumber = 1;
    fLayoutRawWidth = rawWidth;
#endif
    // TODO: This rounding is done to match Flutter tests. Must be removed...
    auto floorWidth = rawWidth;

    if (getApplyRoundingHack()) {
        floorWidth = SkScalarFloorToScalar(floorWidth);
    }

#ifdef ENABLE_TEXT_ENHANCE
    fPaintRegion.reset();
    bool isMaxLinesZero = false;
    if (fParagraphStyle.getMaxLines() == 0) {
        if (fText.size() != 0) {
            isMaxLinesZero = true;
        }
    }
#endif

    if ((!SkIsFinite(rawWidth) || fLongestLine <= floorWidth) &&
        fState >= kLineBroken &&
         fLines.size() == 1 && fLines.front().ellipsis() == nullptr) {
        // Most common case: one line of text (and one line is never justified, so no cluster shifts)
        // We cannot mark it as kLineBroken because the new width can be bigger than the old width
        fWidth = floorWidth;
        fState = kShaped;
    } else if (fState >= kLineBroken && fOldWidth != floorWidth) {
        // We can use the results from SkShaper but have to do EVERYTHING ELSE again
        fState = kShaped;
    } else {
        // Nothing changed case: we can reuse the data from the last layout
    }

#ifdef ENABLE_TEXT_ENHANCE
    this->fUnicodeText = convertUtf8ToUnicode(fText);
    auto paragraphCache = fFontCollection->getParagraphCache();
#endif

    if (fState < kShaped) {
        // Check if we have the text in the cache and don't need to shape it again
#ifdef ENABLE_TEXT_ENHANCE
        if (!paragraphCache->findParagraph(this)) {
#else
        if (!fFontCollection->getParagraphCache()->findParagraph(this)) {
#endif
            if (fState < kIndexed) {
                // This only happens once at the first layout; the text is immutable
                // and there is no reason to repeat it
                if (this->computeCodeUnitProperties()) {
                    fState = kIndexed;
                }
            }
            this->fRuns.clear();
            this->fClusters.clear();
            this->fClustersIndexFromCodeUnit.clear();
            this->fClustersIndexFromCodeUnit.push_back_n(fText.size() + 1, EMPTY_INDEX);
            if (!this->shapeTextIntoEndlessLine()) {
                this->resetContext();

#ifdef ENABLE_TEXT_ENHANCE
                if (isMaxLinesZero) {
                    fExceededMaxLines  = true;
                }
#endif
                // TODO: merge the two next calls - they always come together
                this->resolveStrut();
                this->computeEmptyMetrics();
                this->fLines.clear();

                // Set the important values that are not zero
                fWidth = floorWidth;
                fHeight = fEmptyMetrics.height();
                if (fParagraphStyle.getStrutStyle().getStrutEnabled() &&
                    fParagraphStyle.getStrutStyle().getForceStrutHeight()) {
                    fHeight = fStrutMetrics.height();
                }
#ifdef ENABLE_TEXT_ENHANCE
                if (fParagraphStyle.getMaxLines() == 0) {
                    fHeight = 0;
                }
#endif
                fAlphabeticBaseline = fEmptyMetrics.alphabeticBaseline();
                fIdeographicBaseline = fEmptyMetrics.ideographicBaseline();
                fLongestLine = FLT_MIN - FLT_MAX;  // That is what flutter has
                fMinIntrinsicWidth = 0;
                fMaxIntrinsicWidth = 0;
                this->fOldWidth = floorWidth;
                this->fOldHeight = this->fHeight;

                return;
#ifdef ENABLE_TEXT_ENHANCE
            } else {
                // Add the paragraph to the cache
                paragraphCache->updateParagraph(this);
            }
#else
            } else {
                // Add the paragraph to the cache
                fFontCollection->getParagraphCache()->updateParagraph(this);
            }
#endif
        }
        fState = kShaped;
    }

    if (fState == kShaped) {
        if (isNeedUpdateRunCache() && fOldWidth != floorWidth) {
            paragraphCache->findParagraph(this);
            setNeedUpdateRunCache(false);
        }
        this->resetContext();
        this->resolveStrut();
        this->computeEmptyMetrics();
        this->fLines.clear();
#ifdef ENABLE_TEXT_ENHANCE
        // Initialize indents from ParagraphStyle
        initIndentsFromStyle();
        // fast path
        if (!fHasLineBreaks && !fHasWhitespacesInside && fPlaceholders.size() == 1 &&
            (fRuns.size() == 1 && preCalculateSingleRunAutoSpaceWidth(floorWidth)) &&
            !needBreakShapedTextIntoLines()) {
            positionShapedTextIntoLine(floorWidth);
        } else if (!paragraphCache->GetStoredLayout(*this)) {
            breakShapedTextIntoLines(floorWidth);
            // text breaking did not go to fast path and we did not have cached layout
            paragraphCache->SetStoredLayout(*this);
        }
#else
        this->breakShapedTextIntoLines(floorWidth);
#endif
        fState = kLineBroken;
    }

    if (fState == kLineBroken) {
#ifdef ENABLE_TEXT_ENHANCE
        if (!fTextStyles.empty() &&
            fTextStyles.begin()->fStyle.getLocale().contains("zh-Han") &&
            paragraphStyle().getOrphanCharOptimization() &&
            paragraphStyle().getStrutStyle().getWordBreakType() != WordBreakType::BREAK_ALL) {
                fixOrphanedWords();
        }

        if (paragraphStyle().getVerticalAlignment() != TextVerticalAlign::BASELINE && fLines.size() > 1) {
            // Collect split info for crossing line's run
            std::deque<SplitPoint> splitPoints;
            generateSplitPointsByLines(splitPoints);
            splitRuns(splitPoints);
        }
#endif

        // Build the picture lazily not until we actually have to paint (or never)
        this->resetShifts();
        this->formatLines(fWidth);
        fState = kFormatted;
    }

#ifdef ENABLE_TEXT_ENHANCE
    if (fParagraphStyle.getMaxLines() == 0) {
        fHeight = 0;
        fLines.clear();
    }
#endif

    this->fOldWidth = floorWidth;
    this->fOldHeight = this->fHeight;

    if (getApplyRoundingHack()) {
        // TODO: This rounding is done to match Flutter tests. Must be removed...
        fMinIntrinsicWidth = littleRound(fMinIntrinsicWidth);
        fMaxIntrinsicWidth = littleRound(fMaxIntrinsicWidth);
    }

    // TODO: This is strictly Flutter thing. Must be factored out into some flutter code
    if (fParagraphStyle.getMaxLines() == 1 ||
        (fParagraphStyle.unlimited_lines() && fParagraphStyle.ellipsized())) {
        fMinIntrinsicWidth = fMaxIntrinsicWidth;
    }

    // TODO: Since min and max are calculated differently it's possible to get a rounding error
    //  that would make min > max. Sort it out later, make it the same for now
    if (fMaxIntrinsicWidth < fMinIntrinsicWidth) {
        fMaxIntrinsicWidth = fMinIntrinsicWidth;
    }
#ifdef ENABLE_TEXT_ENHANCE
    if (fParagraphStyle.getMaxLines() == 0) {
        fLineNumber = 0;
    } else {
        fLineNumber = std::max(size_t(1), static_cast<size_t>(fLines.size()));
    }
#endif
    //SkDebugf("layout('%s', %f): %f %f\n", fText.c_str(), rawWidth, fMinIntrinsicWidth, fMaxIntrinsicWidth);
}

#ifdef ENABLE_TEXT_ENHANCE
BlockIndex ParagraphImpl::findBlockByTextIndexReverse(TextIndex textIndex) {
    for (int index = fTextStyles.size() - 1; index >= 0; --index) {
        const auto& block = fTextStyles[index];
        if (block.fRange.start > textIndex) {
            continue;
        }
        return index;
    }
    return EMPTY_INDEX;
}

float ParagraphImpl::getClusterRangeWidth(ClusterRange clusterRange) {
    size_t start = clusterRange.start;
    size_t end = clusterRange.end;
    if (start >= end || end >= clusters().size()) {
        return 0;
    }

    float totalClusterWidth = 0.0f;
    for (size_t i = start; i < end; ++i) {
        totalClusterWidth += cluster(i).width();
    }
    return totalClusterWidth;
}

bool ParagraphImpl::shouldApplyOrphanByWidth(int applyLineIndex, ClusterIndex orphanWordStartClusterIndex) {
    // The feature of orphan char is not triggering: orphan word cross three lines.
    if (orphanWordStartClusterIndex < fLines[applyLineIndex - 1].clustersWithSpaces().start) {
        return false;
    }

    // Balanced line: adjacent lines have the similar width
    // The feature of orphan char is not triggering for balanced line
    SkScalar preLineWidth = fLines[applyLineIndex - 1].width();
    if (applyLineIndex >= BALANCED_LINE_START_INDEX && nearlyEqual(preLineWidth,
        fLines[applyLineIndex - BALANCED_LINE_START_INDEX].width(),
        preLineWidth * ORPHAN_BALANCED_LINE_WIDTH_RATIO)) {
        return false;
    }

    SkScalar prePartOrphanWordWidth = getClusterRangeWidth({orphanWordStartClusterIndex,
        fLines[applyLineIndex - 1].clustersWithSpaces().end});
    SkScalar applyLineLastClusterWidth = cluster(fLines[applyLineIndex].clustersWithSpaces().end - 1).width();
    SkScalar orphanedLinesWidthDiff = fLines[applyLineIndex].width() + 2 * prePartOrphanWordWidth -
        preLineWidth - ORPHAN_APPLICABLE_WIDTH_RATIO * applyLineLastClusterWidth;
    if (orphanedLinesWidthDiff > 0) {
        return false;
    }
    return true;
}

bool ParagraphImpl::needsOrphanFixForLine(int lineIndex) const {
    const TextLine& line = fLines[lineIndex];
    if (fLines[lineIndex].ellipsis()) {
        return false;
    }

    // 处理角标越界
    if ((line.isLastLine() || line.endsWithHardLineBreak()) &&
        (line.startWithIdeographic() || fLines[lineIndex - 1].endWithIdeographic())) {
        return true;
    }
    return false;
}

SkRange<size_t> ParagraphImpl::getWordBoundaryClusterRange(unsigned offset) {
    SkRange<size_t> wordUtf16Range = getWordBoundary(offset);
    ensureUTF16Mapping();
    return {clusterIndex(getUTF8Index(wordUtf16Range.start)), clusterIndex(getUTF8Index(wordUtf16Range.end))};
}

void ParagraphImpl::refreshLongestLine() {
    fLongestLine = 0;
    fLongestLineWithIndent = 0;
    for (const auto& line: fLines) {
        auto longestLine = std::max(line.width(), line.widthWithEllipsisSpaces());
        fLongestLine = std::max(fLongestLine, longestLine);
        fLongestLineWithIndent = std::max(fLongestLineWithIndent, longestLine + detectIndents(line.getLineIndex()) +
            detectTailIndents(line.getLineIndex()));
    }
}

void ParagraphImpl::fixOrphanedWords() {
    if (fLines.size() <= 1) {
        return;
    }

    bool modified = false;
    for (int lineIndex = 1; lineIndex < fLines.size(); ++lineIndex) {
        if (!needsOrphanFixForLine(lineIndex)) {
            continue;
        }

        size_t firstWordStartOfLine = getWordBoundaryClusterRange(fLines[lineIndex].clustersWithSpaces().start).start;
        if (firstWordStartOfLine == 0 || !shouldApplyOrphanByWidth(lineIndex, firstWordStartOfLine)) {
            continue;
        }

        // The reflow below moves clusters across the line break, so the auto/border
        // spacing materialized into both lines (Run::fAutoSpacings and the gap totals
        // counted into their advances) goes stale: the line-start entry gap must move
        // to the reflowed word part. Capture the totals currently materialized for the
        // old ranges with a dry run to re-materialize both lines afterwards. Ellipsis
        // lines re-derive their widths in ellipsis processing and are left alone.
        const bool prevLineHasEllipsis = fLines[lineIndex - 1].ellipsis() != nullptr;
        SkScalar prevLineSpacing = prevLineHasEllipsis ? 0.0f
            : fLines[lineIndex - 1].accumulateAutoSpacing(false);
        SkScalar currLineSpacing = fLines[lineIndex].accumulateAutoSpacing(false);

        SkScalar adjustClusterWidth = fLines[lineIndex].reflowFromPreviousLine(firstWordStartOfLine);
        SkScalar preOriLineHeight = fLines[lineIndex - 1].sizes().height();
        fLines[lineIndex - 1].trimLine(firstWordStartOfLine, adjustClusterWidth);
        SkScalar preAfterLineHeight = fLines[lineIndex - 1].sizes().height();
        fLines[lineIndex].shiftOffsetY(preAfterLineHeight - preOriLineHeight);

        // Re-materialize the spacing for the new ranges, previous line first: the
        // materialization order follows line order so clusters shared by adjacent
        // ghost ranges keep getting their shifts from the later line, exactly as at
        // line creation.
        if (!prevLineHasEllipsis) {
            fLines[lineIndex - 1].rematerializeAutoSpacing(prevLineSpacing);
        }
        fLines[lineIndex].rematerializeAutoSpacing(currLineSpacing);

        modified = true;
    }

    if (!modified) {
        return;
    }

    refreshLongestLine();
}

void ParagraphImpl::includeFontPadding(
    bool isFirstLine, bool isLastLine, InternalLineMetrics& metrics, const TextRange& textRange) {
    if (!paragraphStyle().getIncludeFontPadding() || !(isFirstLine || isLastLine)) {
        return;
    }

    TextStyle textStyle = paragraphStyle().getTextStyle();
    BlockRange blockRange = findAllBlocks(textRange);
    const SkSpan<Block>& blocks = styles();
    if (!blocks.empty() && blockRange.start < blocks.size()) {
        textStyle = blocks[blockRange.start].fStyle;
    }
    for (size_t blockIndex = blockRange.start; blockIndex < blockRange.end; ++blockIndex) {
        const Block& block = blocks[blockIndex];
        if (block.fStyle.getCorrectFontSize() <= textStyle.getCorrectFontSize()) {
            continue;
        }
        textStyle = block.fStyle;
    }

    if (isFirstLine) {
        metrics.extendMetricsTop(
            textStyle.getCorrectFontSize() * DEFAULT_FONT_TOP_PADDING_RATION * TOP_PADDING_SCALE_RATION);
    }
    if (isLastLine) {
        metrics.extendMetricsBottom(
            textStyle.getCorrectFontSize() * DEFAULT_FONT_BOTTOM_PADDING_RATION * BOTTOM_PADDING_SCALE_RATION);
    }
}

void ParagraphImpl::updateSplitRunClusterInfo(const Run& run, bool isSplitRun) {
    size_t posOffset = run.leftToRight() ? cluster(run.clusterRange().start).startPos() :
        cluster(run.clusterRange().end - 1).startPos();
    for (size_t clusterIndex = run.clusterRange().start; clusterIndex < run.clusterRange().end; ++clusterIndex) {
        Cluster& updateCluster = this->cluster(clusterIndex);
        updateCluster.fRunIndex = run.index();
        // If the run has not been split, it only needs to update the run index
        if (!isSplitRun) {
            continue;
        }
        size_t width = updateCluster.size();
        updateCluster.fStart -= posOffset;
        updateCluster.fEnd = updateCluster.fStart + width;
    }
}

void ParagraphImpl::refreshLines() {
    for (TextLine& line : fLines) {
        line.refresh();
    }
}

bool ParagraphImpl::isTailOfLineNeedSplit(const Run& lineLastRun, size_t lineEnd, bool hasGenerated) {
    return !hasGenerated && ((lineLastRun.clusterRange().end != lineEnd) ||
        // Special case: the line of last run combines a hard break, such as "<\n"
        (cluster(lineEnd - 1).isHardBreak() &&
        !cluster(runByCluster(lineEnd - 1).clusterRange().start).isHardBreak()));
}

void ParagraphImpl::generateSplitPoint(
    std::deque<SplitPoint>& splitPoints, const Run& run, ClusterRange lineRange, size_t lineIndex) {
    size_t startIndex =
        std::max(cluster(lineRange.start).textRange().start, cluster(run.clusterRange().start).textRange().start);
    size_t endIndex =
        std::min(cluster(lineRange.end - 1).textRange().end, cluster(run.clusterRange().end- 1).textRange().end);
    // The run cross line
    splitPoints.push_back({lineIndex, run.index(), startIndex, endIndex});
}

void ParagraphImpl::generateSplitPointsByLines(std::deque<SplitPoint>& splitPoints) {
    for (size_t lineIndex = 0; lineIndex < (size_t)fLines.size(); ++lineIndex) {
        const TextLine& line = fLines[lineIndex];
        ClusterRange lineClusterRange = line.clustersWithSpaces();
        // Avoid abnormal split of the last line
        if (lineIndex == (size_t)fLines.size() - 1 && line.clusters().end > 0) {
            size_t lineEnd = line.clusters().end - 1;
            lineClusterRange.end = cluster(lineEnd).run().clusterRange().end;
        }
        // Skip blank line
        if (lineClusterRange.empty()) {
            continue;
        }

        size_t lineStart = lineClusterRange.start;
        size_t lineEnd = lineClusterRange.end;
        // The next line's starting cluster index
        const Run& lineFirstRun = runByCluster(lineStart);
        const Run& lineLastRun = runByCluster(lineEnd - 1);
        // Each line may have 0, 1, or 2 Runs need to be split
        bool onlyGenerateOnce{false};
        if (lineFirstRun.clusterRange().start != lineStart) {
            generateSplitPoint(splitPoints, lineFirstRun, lineClusterRange, lineIndex);

            if (lineFirstRun.index() == lineLastRun.index()) {
                onlyGenerateOnce = true;
            }
        }

        if (isTailOfLineNeedSplit(lineLastRun, lineEnd, onlyGenerateOnce)) {
            generateSplitPoint(splitPoints, lineLastRun, lineClusterRange, lineIndex);
        }
    }
}

std::optional<SplitPoint> ParagraphImpl::generateSplitPoint(const ClusterRange& clusterRange) {
    if (clusterRange.empty()) {
        return std::nullopt;
    }

    const Cluster& startCluster = cluster(clusterRange.start);
    const Cluster& endCluster = cluster(clusterRange.end - 1);
    if (startCluster.runIndex() != endCluster.runIndex()) {
        return std::nullopt;
    }

    SplitPoint splitPoint;
    splitPoint.runIndex = startCluster.run().index();
    splitPoint.headTextIndex = startCluster.textRange().start;
    splitPoint.tailTextIndex = endCluster.textRange().end;
    auto it = std::find_if(fLines.begin(), fLines.end(), [&](const TextLine& line) {
        return line.clustersWithSpaces().contains(clusterRange);
    });
    splitPoint.lineIndex = (it != fLines.end()) ? std::distance(fLines.begin(), it) : -1;
    return splitPoint;
}

void ParagraphImpl::generateRunsBySplitPoints(std::deque<SplitPoint>& splitPoints,
    skia_private::TArray<Run, false>& runs) {
    size_t newRunGlobalIndex = 0;
    for (size_t runIndex = 0; runIndex < (size_t)fRuns.size(); ++runIndex) {
        Run& run = fRuns[runIndex];
        if (splitPoints.empty() || splitPoints.front().runIndex != run.fIndex) {
            // No need to split
            run.fIndex = newRunGlobalIndex++;
            updateSplitRunClusterInfo(run, false);
            runs.push_back(run);
            continue;
        }

        // Generate all split runs of this run before committing any of them, so a
        // failed split point never leaves the run partially split (clusters already
        // re-based to split runs that would be discarded).
        skia_private::TArray<Run, false> pendingSplits;
        bool splitFailed = false;
        while (!splitPoints.empty() && splitPoints.front().runIndex == runIndex) {
            SplitPoint& splitPoint = splitPoints.front();
            pendingSplits.push_back(Run{run, newRunGlobalIndex + pendingSplits.size()});
            if (!run.generateSplitRun(pendingSplits.back(), splitPoint)) {
                splitFailed = true;
                break;
            }
            splitPoints.pop_front();
        }

        if (!splitFailed && !pendingSplits.empty()) {
            for (Run& splitRun : pendingSplits) {
                updateSplitRunClusterInfo(splitRun, true);
                runs.push_back(std::move(splitRun));
            }
            newRunGlobalIndex += pendingSplits.size();
        } else {
            // Fallback: generateSplitRun only copies data out of the original run,
            // so the whole run is still intact. Keep it unsplit and drop all its
            // split points to avoid losing glyphs and corrupting cluster info.
            LOGE("Failed to generate split run, keep the whole run instead");
            run.fIndex = newRunGlobalIndex++;
            updateSplitRunClusterInfo(run, false);
            runs.push_back(run);
            while (!splitPoints.empty() && splitPoints.front().runIndex == runIndex) {
                splitPoints.pop_front();
            }
        }
    }
}

void ParagraphImpl::splitRuns(std::deque<SplitPoint>& splitPoints) {
    if (splitPoints.empty()) {
        return;
    }
    skia_private::TArray<Run, false> newRuns;
    generateRunsBySplitPoints(splitPoints, newRuns);
    if (newRuns.empty()) {
        return;
    }
    fRuns = std::move(newRuns);
    refreshLines();
}

bool ParagraphImpl::isShapedCompressHeadPunctuation(ClusterIndex clusterIndex)
{
    Cluster& originCluster = cluster(clusterIndex);
    if ((!paragraphStyle().getCompressHeadPunctuation()) || (!originCluster.isCompressPunctuation())) {
        return false;
    }
    // Shape a single cluster to get compressed glyph information.
    TextRange headPuncRange = originCluster.textRange();
    BlockRange headPuncBlockRange = findAllBlocks(headPuncRange);
    Block& compressBlock = block(headPuncBlockRange.start);
    TArray<SkShaper::Feature> adjustedFeatures = getAdjustedFontFeature(compressBlock, headPuncRange);
    Run& originRun = originCluster.run();
    TextStyle updateTextStyle = compressBlock.fStyle;

    SkSpan<const char> headPuncSpan = text(headPuncRange);
    SkString headPuncStr = SkString(headPuncSpan.data(), headPuncSpan.size());
    std::unique_ptr<Run> headCompressPuncRun = shapeString(headPuncStr, updateTextStyle, originRun.fFont.GetTypeface(),
        adjustedFeatures.data(), adjustedFeatures.size());
    if (headCompressPuncRun == nullptr) {
        return false;
    }
    if (nearlyEqual(originCluster.width(), headCompressPuncRun->advances()[0].x())) {
        return false;
    }
     // Directly replace glyphs in the original run (no split, no refreshLines).
    size_t glyphStart = originCluster.startPos();
    size_t oldGlyphCount = originCluster.endPos() - originCluster.startPos();
    originRun.replaceCompressedGlyphs(glyphStart, oldGlyphCount, *headCompressPuncRun);

    // Update cluster width to reflect compressed advance.
    originCluster.updateWidth(headCompressPuncRun->fAdvance.fX);

    return true;
}

std::unique_ptr<Run> ParagraphImpl::shapeString(const SkString& str, const TextStyle& textStyle,
    std::shared_ptr<RSTypeface> typeface, const SkShaper::Feature* features, size_t featuresSize)
{
    auto shaped = [&](std::shared_ptr<RSTypeface> typeface, bool fallback) -> std::unique_ptr<Run> {
        ShapeHandler handler(textStyle.getHeight(), textStyle.getHalfLeading(), textStyle.getTotalVerticalShift(), str);
        RSFont font(typeface, textStyle.getCorrectFontSize(), 1, 0);
        font.SetEdging(textStyle.getFontEdging());
        font.SetHinting(RSDrawing::FontHinting::SLIGHT);
        font.SetSubpixel(true);
        std::unique_ptr<SkShaper> shaper = SkShapers::HB::ShapeDontWrapOrReorder(this->getUnicode(),
            fallback ? RSFontMgr::CreateDefaultFontMgr() : RSFontMgr::CreateDefaultFontMgr());
        const SkBidiIterator::Level defaultLevel = SkBidiIterator::kLTR;
        const char* utf8 = str.c_str();
        size_t utf8Bytes = str.size();

        std::unique_ptr<SkShaper::BiDiRunIterator> bidi = SkShapers::unicode::BidiRunIterator(this->getUnicode(), utf8,
            utf8Bytes, defaultLevel);
        SkASSERT(bidi);
        std::unique_ptr<SkShaper::LanguageRunIterator> language = SkShaper::MakeStdLanguageRunIterator(utf8, utf8Bytes);
        SkASSERT(language);
        std::unique_ptr<SkShaper::ScriptRunIterator> script = SkShapers::HB::ScriptRunIterator(utf8, utf8Bytes);
        SkASSERT(script);
        std::unique_ptr<SkShaper::FontRunIterator> fontRuns = SkShaper::MakeFontMgrRunIterator(utf8, utf8Bytes, font,
            RSFontMgr::CreateDefaultFontMgr());
        SkASSERT(fontRuns);

        shaper->shape(utf8, utf8Bytes, *fontRuns, *bidi, *script, *language, features, featuresSize,
                      std::numeric_limits<SkScalar>::max(), &handler);
        auto shapedRun = handler.run();

        shapedRun->fTextRange = TextRange(0, str.size());
        shapedRun->fOwner = this;
        return shapedRun;
    };
    // Using the specified typeface.
    auto run = shaped(typeface, false);
    if (run->isResolved()) {
        return run;
    }
    return nullptr;
}

TArray<SkShaper::Feature> ParagraphImpl::getAdjustedFontFeature(Block& compressBlock,
    TextRange headPunctuationRange)
{
    TArray<SkShaper::Feature> features;
    const TextStyle& updateTextStyle  = compressBlock.fStyle;

    for (auto& ff : updateTextStyle.getFontFeatures()) {
        //  Font Feature size always is 4.
        if (ff.fName.size() != 4) {
            TEXT_LOGW("Incorrect font feature: %{public}s = %{public}d", ff.fName.c_str(), ff.fValue);
            continue;
        }
        SkShaper::Feature feature = {
            SkSetFourByteTag(ff.fName[0], ff.fName[1], ff.fName[FEATURE_NAME_INDEX_TWO],
                ff.fName[FEATURE_NAME_INDEX_THREE]),
            SkToU32(ff.fValue),
            compressBlock.fRange.start,
            compressBlock.fRange.end
        };
        features.emplace_back(feature);
    }
    features.emplace_back(SkShaper::Feature{
        // Apply ss08 font feature to compress punctuation.
        SkSetFourByteTag('s', 's', '0', '8'), 1, compressBlock.fRange.start, compressBlock.fRange.end
    });
    // Map the block's features to subranges within the unresolved range.
    TArray<SkShaper::Feature> adjustedFeatures(features.size());
    for (const SkShaper::Feature& feature : features) {
        SkRange<size_t> featureRange(feature.start, feature.end);
        if (headPunctuationRange.intersects(featureRange)) {
            SkRange<size_t> adjustedRange = headPunctuationRange.intersection(featureRange);
            adjustedRange.Shift(-static_cast<std::make_signed_t<size_t>>(headPunctuationRange.start));
            adjustedFeatures.push_back({feature.tag, feature.value, adjustedRange.start, adjustedRange.end});
        }
    }
    return adjustedFeatures;
}

bool ParagraphImpl::needBreakShapedTextIntoLines()
{
    Cluster& headCluster = cluster(0);
    if (paragraphStyle().getCompressHeadPunctuation() && headCluster.isCompressPunctuation()) {
        return true;
    }
    return false;
}
#endif

void ParagraphImpl::paint(SkCanvas* canvas, SkScalar x, SkScalar y) {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
    crashdump::ParagraphScope crashScope(this, "paint");
    if (fState >= kFormatted) {
        fState = kDrawn;
    }
#endif
    CanvasParagraphPainter painter(canvas);
    paint(&painter, x, y);
}

void ParagraphImpl::paint(ParagraphPainter* painter, SkScalar x, SkScalar y) {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
    crashdump::ParagraphScope crashScope(this, "paint");
    if (fState >= kFormatted) {
        fState = kDrawn;
    }
    // Reset all text style vertical shift
    for (Block& block : fTextStyles) {
        block.fStyle.setVerticalAlignShift(0.0);
    }
#endif
    for (auto& line : fLines) {
#ifdef ENABLE_TEXT_ENHANCE
        line.updateTextLinePaintAttributes();
#endif
        line.paint(painter, x, y);
    }
}

#ifdef ENABLE_TEXT_ENHANCE
void ParagraphImpl::paint(ParagraphPainter* painter, RSPath* path, SkScalar hOffset, SkScalar vOffset) {
    TEXT_TRACE_FUNC();
    crashdump::ParagraphScope crashScope(this, "paintOnPath");
    if (fState >= kFormatted) {
        fState = kDrawn;
    }
    auto& style = fTextStyles[0].fStyle;
    float align = 0.0f;
    switch (paragraphStyle().getTextAlign()) {
        case TextAlign::kCenter:
            align = -0.5f;
            break;
        case TextAlign::kRight:
            align = -1.0f;
            break;
        default:
            break;
    }
    hOffset += align * (fMaxIntrinsicWidth - style.getLetterSpacing() - path->GetLength(false));
    for (auto& line : fLines) {
        line.paint(painter, path, hOffset, vOffset);
    }
}

TextRange ParagraphImpl::getUtf16TextRange() {
    this->ensureUTF16Mapping();
    return TextRange(0, getUTF16Index(fTextStyles.back().fRange.end));
}

TextRange ParagraphImpl::getEllipsisTextRange() {
    if (fState < kLineBroken) {
        return EMPTY_RANGE;
    }
    if (!fEllipsisRange.empty()) {
        return fEllipsisRange;
    }
    this->ensureUTF16Mapping();
    for (const auto& line: fLines) {
        if (line.getTextRangeReplacedByEllipsis().empty()) {
            continue;
        }
        auto ellipsisClusterRange = line.getTextRangeReplacedByEllipsis();
        return TextRange(getUTF16Index(ellipsisClusterRange.start),
                                      getUTF16Index(ellipsisClusterRange.end));
    }
    return EMPTY_RANGE;
}
#endif

void ParagraphImpl::resetContext() {
    fAlphabeticBaseline = 0;
    fHeight = 0;
    fWidth = 0;
    fIdeographicBaseline = 0;
    fMaxIntrinsicWidth = 0;
    fMinIntrinsicWidth = 0;
    fLongestLine = 0;
#ifdef ENABLE_TEXT_ENHANCE
    fLongestLineWithIndent = 0;
#endif
    fMaxWidthWithTrailingSpaces = 0;
    fExceededMaxLines = false;
}

#ifdef ENABLE_TEXT_ENHANCE
// Structure to hold email word enhancement state
struct EmailWordEnhancementState {
    size_t wordStart = 0;
    bool foundAt = false;
    bool foundDotAfterAt = false;
};

// Helper function to add soft line breaks for email word characters
static void addSoftBreaksForEmailWord(
    skia_private::TArray<SkUnicode::CodeUnitFlags, true>& properties, size_t wordStart, size_t wordEnd)
{
    for (size_t j = wordStart + 1; j < wordEnd; ++j) {
        properties[j] |= SkUnicode::CodeUnitFlags::kSoftLineBreakBefore;
    }
}

// Apply HighQuality + ByWord enhancement (email detection) for a single code unit
static void applyHighQualityByWordEnhancementInLoop(
    int textIndex,
    const SkString& text,
    skia_private::TArray<SkUnicode::CodeUnitFlags, true>& codeUnitProperties,
    EmailWordEnhancementState& emailState)
{
    // Check if we hit a word boundary (space or end of text)
    if (SkUnicode::hasSoftLineBreakFlag(codeUnitProperties[textIndex])) {
        // Check if the word is an email (contains @ followed by .)
        if (emailState.foundAt && emailState.foundDotAfterAt) {
            // This is an email word, add soft breaks before each character (except first)
            addSoftBreaksForEmailWord(codeUnitProperties, emailState.wordStart, textIndex);
        }
        // Reset for next word
        emailState.wordStart = textIndex + 1;
        emailState.foundAt = false;
        emailState.foundDotAfterAt = false;
    } else {
        // Check for @ and . characters in order
        if (textIndex < static_cast<int>(text.size())) {
            if (text[textIndex] == '@') {
                emailState.foundAt = true;
            } else if (emailState.foundAt && text[textIndex] == '.') {
                emailState.foundDotAfterAt = true;
            }
        }
    }
}

// Process code unit properties with enhancements - member function version
void ParagraphImpl::processCodeUnitsWithEnhancements() {
    // Get some information about trailing spaces / hard line breaks
    fTrailingSpaces = fText.size();
    TextIndex firstWhitespace = EMPTY_INDEX;

    // Initialize enhancement state and flags
    EmailWordEnhancementState emailState;
    bool useLocaleForTextBreak = this->paragraphStyle().getUseLocaleForTextBreak();
    bool enableHighQuality = useLocaleForTextBreak &&
        getLineBreakStrategy() == LineBreakStrategy::HIGH_QUALITY;

    // Process all code units in a single loop
    for (int i = 0; i < fCodeUnitProperties.size(); ++i) {
        auto flags = fCodeUnitProperties[i];

        // Track trailing spaces and whitespace
        if (SkUnicode::hasPartOfWhiteSpaceBreakFlag(flags)) {
            if (fTrailingSpaces == fText.size()) {
                fTrailingSpaces = i;
            }
            if (firstWhitespace == EMPTY_INDEX) {
                firstWhitespace = i;
            }
        } else {
            fTrailingSpaces = fText.size();
        }

        // Track hard line breaks
        if (SkUnicode::hasHardLineBreakFlag(flags)) {
            fHasLineBreaks = true;
        }
        // Apply HighQuality + ByWord enhancement (email detection)
        if (enableHighQuality) {
            applyHighQualityByWordEnhancementInLoop(i, fText, fCodeUnitProperties, emailState);
        }
    }

    // Handle end of text for email word enhancement
    if (enableHighQuality && fText.size() > 0 && emailState.foundAt && emailState.foundDotAfterAt) {
        // This is an email word, add soft breaks before each character (except first)
        addSoftBreaksForEmailWord(fCodeUnitProperties, emailState.wordStart, fText.size());
    }

    if (firstWhitespace < fTrailingSpaces) {
        fHasWhitespacesInside = true;
    }
}
#endif

// shapeTextIntoEndlessLine is the thing that calls this method
#ifdef ENABLE_TEXT_ENHANCE
bool ParagraphImpl::computeCodeUnitProperties() {
    TEXT_TRACE_FUNC();
    if (nullptr == fUnicode) {
        return false;
    }

    fBidiRegions.clear();
    // Get bidi regions
    auto textDirection = fParagraphStyle.getTextDirection() == TextDirection::kLtr
                              ? SkUnicode::TextDirection::kLTR
                              : SkUnicode::TextDirection::kRTL;
    if (!fUnicode->getBidiRegions(fText.c_str(), fText.size(), textDirection, &fBidiRegions)) {
        return false;
    }

    // Collect all spaces and some extra information
    // (and also substitute \t with a space while we are at it)
    if (this->paragraphStyle().getUseLocaleForTextBreak()) {
        // Use locale for text breaking when enabled
        SkString locale = this->paragraphStyle().getTextStyle().getLocale();
        if (!fUnicode->computeCodeUnitFlags(&fText[0],
                                            fText.size(),
                                            this->paragraphStyle().getReplaceTabCharacters() ||
                                            (!(this->paragraphStyle().getTextTab().location < 1.0)),
                                            locale.c_str(),
                                            &fCodeUnitProperties)) {
            return false;
        }
    } else {
        // Don't use locale for text breaking
        if (!fUnicode->computeCodeUnitFlags(&fText[0],
                                            fText.size(),
                                            this->paragraphStyle().getReplaceTabCharacters() ||
                                            (!(this->paragraphStyle().getTextTab().location < 1.0)),
                                            &fCodeUnitProperties)) {
            return false;
        }
    }

    // Process code units with all enhancements in a single loop
    processCodeUnitsWithEnhancements();

    return true;
}
#else
bool ParagraphImpl::computeCodeUnitProperties() {
    if (nullptr == fUnicode) {
        return false;
    }

    // Get bidi regions
    auto textDirection = fParagraphStyle.getTextDirection() == TextDirection::kLtr
                              ? SkUnicode::TextDirection::kLTR
                              : SkUnicode::TextDirection::kRTL;
    if (!fUnicode->getBidiRegions(fText.c_str(), fText.size(), textDirection, &fBidiRegions)) {
        return false;
    }

    // Collect all spaces and some extra information
    // (and also substitute \t with a space while we are at it)
    if (!fUnicode->computeCodeUnitFlags(&fText[0],
                                        fText.size(),
                                        this->paragraphStyle().getReplaceTabCharacters(),
                                        &fCodeUnitProperties)) {
        return false;
    }

    // Get some information about trailing spaces / hard line breaks
    fTrailingSpaces = fText.size();
    TextIndex firstWhitespace = EMPTY_INDEX;
    for (int i = 0; i < fCodeUnitProperties.size(); ++i) {
        auto flags = fCodeUnitProperties[i];
        if (SkUnicode::hasPartOfWhiteSpaceBreakFlag(flags)) {
            if (fTrailingSpaces == fText.size()) {
                fTrailingSpaces = i;
            }
            if (firstWhitespace == EMPTY_INDEX) {
                firstWhitespace = i;
            }
        } else {
            fTrailingSpaces = fText.size();
        }
        if (SkUnicode::hasHardLineBreakFlag(flags)) {
            fHasLineBreaks = true;
        }
    }

    if (firstWhitespace < fTrailingSpaces) {
        fHasWhitespacesInside = true;
    }

    return true;
}
#endif

static bool is_ascii_7bit_space(int c) {
    SkASSERT(c >= 0 && c <= 127);

    // Extracted from https://en.wikipedia.org/wiki/Whitespace_character
    //
    enum WS {
        kHT    = 9,
        kLF    = 10,
        kVT    = 11,
        kFF    = 12,
        kCR    = 13,
        kSP    = 32,    // too big to use as shift
    };
#define M(shift)    (1 << (shift))
    constexpr uint32_t kSpaceMask = M(kHT) | M(kLF) | M(kVT) | M(kFF) | M(kCR);
    // we check for Space (32) explicitly, since it is too large to shift
    return (c == kSP) || (c <= 31 && (kSpaceMask & M(c)));
#undef M
}

#ifdef ENABLE_TEXT_ENHANCE
static const std::vector<SkRange<SkUnichar>> CJK_UNICODE_SET = {
    SkRange<SkUnichar>(0x1100, 0x11FF),
    SkRange<SkUnichar>(0x2E80, 0x2EFF),
    // [0x3040, 0x309F](Hiragana) + [0x30A0, 0x30FF](Katakana)
    SkRange<SkUnichar>(0x3040, 0x30FF),
    SkRange<SkUnichar>(0x3130, 0x318F),
    // [0x31C0, 0x31EF](CJK Strokes) + [0x31F0, 0x31FF](Katakana Phonetic Extensions)
    SkRange<SkUnichar>(0x31C0, 0x31FF),
    SkRange<SkUnichar>(0x3400, 0x4DBF),
    SkRange<SkUnichar>(0x4E00, 0x9FFF),
    SkRange<SkUnichar>(0xAC00, 0xD7AF),
    SkRange<SkUnichar>(0xF900, 0xFAFF),
    SkRange<SkUnichar>(0x20000, 0x2A6DF),
/*
    [0x2A700, 0x2B73F](CJK Unified Ideographs Extension C) +
    [0x2B740, 0x2B81F](CJK Unified Ideographs Extension D) +
    [0x2B820, 0x2CEAF](CJK Unified Ideographs Extension E) +
    [0x2CEB0, 0x2EBEF](CJK Unified Ideographs Extension F)
*/
    SkRange<SkUnichar>(0x2A700, 0x2EBEF),
    SkRange<SkUnichar>(0x2F800, 0x2FA1F),
    SkRange<SkUnichar>(0x30000, 0x3134F),
};

static const std::vector<SkRange<SkUnichar>> WESTERN_UNICODE_SET = {
    SkRange<SkUnichar>(0x0030, 0x0039), // Number
    SkRange<SkUnichar>(0x0041, 0x005A), // Base Latin
    SkRange<SkUnichar>(0x0061, 0x007A),
    SkRange<SkUnichar>(0x00C0, 0x00FF), // Latin Extended-1: À-ÿ
    SkRange<SkUnichar>(0x0100, 0x017F), // Latin Extended-A: Ā-ſ
    SkRange<SkUnichar>(0x018F, 0x0192), // Latin Extended-B (specific ranges)
    SkRange<SkUnichar>(0x01A0, 0x01A1),
    SkRange<SkUnichar>(0x01AF, 0x01B0),
    SkRange<SkUnichar>(0x01CD, 0x01DC),
    SkRange<SkUnichar>(0x01E5, 0x01E5),
    SkRange<SkUnichar>(0x01E7, 0x01E7),
    SkRange<SkUnichar>(0x01E9, 0x01E9),
    SkRange<SkUnichar>(0x01EF, 0x01F0),
    SkRange<SkUnichar>(0x01F9, 0x01FF),
    SkRange<SkUnichar>(0x0218, 0x0219),
    SkRange<SkUnichar>(0x021A, 0x021B),
    SkRange<SkUnichar>(0x021F, 0x021F),
    SkRange<SkUnichar>(0x0237, 0x0237),
    SkRange<SkUnichar>(0x0386, 0x0386), // Greek and Coptic
    SkRange<SkUnichar>(0x0388, 0x038A),
    SkRange<SkUnichar>(0x038C, 0x038C),
    SkRange<SkUnichar>(0x038E, 0x038F),
    SkRange<SkUnichar>(0x0390, 0x03A1),
    SkRange<SkUnichar>(0x03A3, 0x03CE),
    SkRange<SkUnichar>(0x03D1, 0x03D2),
    SkRange<SkUnichar>(0x03D6, 0x03D6),
    SkRange<SkUnichar>(0x0400, 0x045F), // Cyrillic
    SkRange<SkUnichar>(0x0462, 0x0463),
    SkRange<SkUnichar>(0x046B, 0x046B),
    SkRange<SkUnichar>(0x0472, 0x0475),
    SkRange<SkUnichar>(0x0490, 0x0493),
    SkRange<SkUnichar>(0x0497, 0x0497),
    SkRange<SkUnichar>(0x049A, 0x049D),
    SkRange<SkUnichar>(0x04A2, 0x04A3),
    SkRange<SkUnichar>(0x04AE, 0x04B3),
    SkRange<SkUnichar>(0x04B8, 0x04BB),
    SkRange<SkUnichar>(0x04CA, 0x04CA),
    SkRange<SkUnichar>(0x04D8, 0x04D9),
    SkRange<SkUnichar>(0x04E8, 0x04E9),
    SkRange<SkUnichar>(0x1E00, 0x1E01), // Latin Extended Additional
    SkRange<SkUnichar>(0x1E3E, 0x1E3F),
    SkRange<SkUnichar>(0x1E80, 0x1E85),
    SkRange<SkUnichar>(0x1EA0, 0x1EF9),
    SkRange<SkUnichar>(0x1F45, 0x1F45), // Greek Extended
    SkRange<SkUnichar>(0x1F4D, 0x1F4D)
};

constexpr SkUnichar COPYRIGHT_UNICODE = 0x00A9;

struct UnicodeIdentifier {
    static bool cmp(SkRange<SkUnichar> a, SkRange<SkUnichar> b) {
        return a.start < b.start;
    }
    const std::vector<SkRange<SkUnichar>>& fUnicodeSet;
    explicit UnicodeIdentifier(const std::vector<SkRange<SkUnichar>>& unicodeSet) : fUnicodeSet(unicodeSet) {}
    bool exist(SkUnichar c) const {
        auto pos = std::upper_bound(fUnicodeSet.begin(), fUnicodeSet.end(), SkRange<SkUnichar>(c, c), cmp);
        if (pos == fUnicodeSet.begin()) {
            return false;
        }
        --pos;
        return pos->end >= c;
    }
};

static const UnicodeIdentifier CJK_IDENTIFIER(CJK_UNICODE_SET);
static const UnicodeIdentifier WESTERN_IDENTIFIER(WESTERN_UNICODE_SET);

static Cluster::AutoSpacingFlag recognizeUnicodeAutoSpacingFlag(ParagraphImpl& paragraph, SkUnichar unicode)
{
    if (!paragraph.isAutoSpaceEnabled()) {
        return Cluster::AutoSpacingFlag::NoFlag;
    }
    if (WESTERN_IDENTIFIER.exist(unicode)) {
        return Cluster::AutoSpacingFlag::Western;
    }
    if (CJK_IDENTIFIER.exist(unicode)) {
        return Cluster::AutoSpacingFlag::CJK;
    }
    if (unicode == COPYRIGHT_UNICODE) {
        return Cluster::AutoSpacingFlag::Copyright;
    }
    return Cluster::AutoSpacingFlag::NoFlag;
}
#endif
Cluster::Cluster(ParagraphImpl* owner,
                 RunIndex runIndex,
                 size_t start,
                 size_t end,
                 SkSpan<const char> text,
                 SkScalar width,
                 SkScalar height)
        : fOwner(owner)
        , fRunIndex(runIndex)
        , fTextRange(text.begin() - fOwner->text().begin(), text.end() - fOwner->text().begin())
        , fGraphemeRange(EMPTY_RANGE)
        , fStart(start)
        , fEnd(end)
        , fWidth(width)
        , fHeight(height)
        , fHalfLetterSpacing(0.0)
        , fIsIdeographic(false) {
    size_t whiteSpacesBreakLen = 0;
    size_t intraWordBreakLen = 0;

    const char* ch = text.begin();
    if (text.end() - ch == 1 && *(const unsigned char*)ch <= 0x7F) {
        // I am not even sure it's worth it if we do not save a unicode call
        if (is_ascii_7bit_space(*ch)) {
            ++whiteSpacesBreakLen;
        }
#ifdef ENABLE_TEXT_ENHANCE
        fIsPunctuation = fOwner->codeUnitHasProperty(fTextRange.start, SkUnicode::CodeUnitFlags::kPunctuation);
        fIsEllipsis = fOwner->codeUnitHasProperty(fTextRange.start, SkUnicode::CodeUnitFlags::kEllipsis);
#endif
    } else {
        for (auto i = fTextRange.start; i < fTextRange.end; ++i) {
            if (fOwner->codeUnitHasProperty(i, SkUnicode::CodeUnitFlags::kPartOfWhiteSpaceBreak)) {
                ++whiteSpacesBreakLen;
            }
            if (fOwner->codeUnitHasProperty(i, SkUnicode::CodeUnitFlags::kPartOfIntraWordBreak)) {
                ++intraWordBreakLen;
            }
            if (fOwner->codeUnitHasProperty(i, SkUnicode::CodeUnitFlags::kIdeographic)) {
                fIsIdeographic = true;
            }
#ifdef ENABLE_TEXT_ENHANCE
            fIsPunctuation = fOwner->codeUnitHasProperty(i, SkUnicode::CodeUnitFlags::kPunctuation) | fIsPunctuation;
            fIsEllipsis = fOwner->codeUnitHasProperty(i, SkUnicode::CodeUnitFlags::kEllipsis) | fIsEllipsis;
            fNeedCompressPunctuation = fOwner->codeUnitHasProperty(i,
                SkUnicode::CodeUnitFlags::kNeedCompressHeadPunctuation);
#endif
        }
    }

    fIsWhiteSpaceBreak = whiteSpacesBreakLen == fTextRange.width();
    fIsIntraWordBreak = intraWordBreakLen == fTextRange.width();
    fIsHardBreak = fOwner->codeUnitHasProperty(fTextRange.end,
                                               SkUnicode::CodeUnitFlags::kHardLineBreakBefore);
#ifdef ENABLE_TEXT_ENHANCE
    fIsTabulation = fOwner->codeUnitHasProperty(fTextRange.start,
                                                SkUnicode::CodeUnitFlags::kTabulation);
    auto unicodeStart = fOwner->getUnicodeIndex(fTextRange.start);
    auto unicodeEnd = fOwner->getUnicodeIndex(fTextRange.end);
    SkUnichar unicode = 0;
    if (unicodeEnd - unicodeStart == 1 && unicodeStart < fOwner->unicodeText().size()) {
        unicode = fOwner->unicodeText()[unicodeStart];
    }

    auto curAutoSpacingFlag = recognizeUnicodeAutoSpacingFlag(*fOwner, unicode);
    auto lastAutoSpacingFlag = fOwner->getLastAutoSpacingFlag();
    fNeedAutoSpacing = curAutoSpacingFlag != Cluster::AutoSpacingFlag::NoFlag &&
        curAutoSpacingFlag != lastAutoSpacingFlag && lastAutoSpacingFlag != Cluster::AutoSpacingFlag::NoFlag;
    fOwner->setLastAutoSpacingFlag(curAutoSpacingFlag);
#endif
}

SkScalar Run::calculateWidth(size_t start, size_t end, bool clip) const {
    SkASSERT(start <= end);
    // clip |= end == size();  // Clip at the end of the run?
    auto correction = 0.0f;
    if (end > start && !fJustificationShifts.empty()) {
        // This is not a typo: we are using Point as a pair of SkScalars
        correction = fJustificationShifts[end - 1].fX -
                     fJustificationShifts[start].fY;
    }
#ifdef ENABLE_TEXT_ENHANCE
    if (end > start && !fAutoSpacings.empty()) {
        // This is not a tyopo: we are using Point as a pair of SkScalars
        correction += fAutoSpacings[end - 1].fX - fAutoSpacings[start].fY;
    }
#endif
    return posX(end) - posX(start) + correction;
}

// In some cases we apply spacing to glyphs first and then build the cluster table, in some we do
// the opposite - just to optimize the most common case.
void ParagraphImpl::applySpacingAndBuildClusterTable() {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
#endif
    // Check all text styles to see what we have to do (if anything)
    size_t letterSpacingStyles = 0;
    bool hasWordSpacing = false;
    for (auto& block : fTextStyles) {
        if (block.fRange.width() > 0) {
            if (!SkScalarNearlyZero(block.fStyle.getLetterSpacing())) {
                ++letterSpacingStyles;
            }
            if (!SkScalarNearlyZero(block.fStyle.getWordSpacing())) {
                hasWordSpacing = true;
            }
        }
    }

    if (letterSpacingStyles == 0 && !hasWordSpacing) {
        // We don't have to do anything about spacing (most common case)
        this->buildClusterTable();
        return;
    }

    if (letterSpacingStyles == 1 && !hasWordSpacing && fTextStyles.size() == 1 &&
        fTextStyles[0].fRange.width() == fText.size() && fRuns.size() == 1) {
        // We have to letter space the entire paragraph (second most common case)
        auto& run = fRuns[0];
        auto& style = fTextStyles[0].fStyle;
#ifndef ENABLE_TEXT_ENHANCE
        run.addSpacesEvenly(style.getLetterSpacing());
#endif
        this->buildClusterTable();
#ifdef ENABLE_TEXT_ENHANCE
        SkScalar shift = 0;
        run.iterateThroughClusters([this, &run, &shift, &style](Cluster* cluster) {
            run.shift(cluster, shift);
            if (codeUnitHasProperty(cluster->textRange().start, SkUnicode::CodeUnitFlags::kControl) &&
                paragraphStyle().getDisableSpacingForControlChar()) {
                return;
            }
            shift += run.addSpacesEvenly(style.getLetterSpacing(), cluster);
        });
#else
        // This is something Flutter requires
        for (auto& cluster : fClusters) {
            cluster.setHalfLetterSpacing(style.getLetterSpacing()/2);
        }
#endif
        return;
    }

    // The complex case: many text styles with spacing (possibly not adjusted to glyphs)
    this->buildClusterTable();

    // Walk through all the clusters in the direction of shaped text
    // (we have to walk through the styles in the same order, too)
    // Not breaking the iteration on every run!
    SkScalar shift = 0;
    bool soFarWhitespacesOnly = true;
    bool wordSpacingPending = false;
    Cluster* lastSpaceCluster = nullptr;
    for (auto& run : fRuns) {

        // Skip placeholder runs
        if (run.isPlaceholder()) {
            continue;
        }

        run.iterateThroughClusters([this, &run, &shift, &soFarWhitespacesOnly, &wordSpacingPending, &lastSpaceCluster](Cluster* cluster) {
            // Shift the cluster (shift collected from the previous clusters)
            run.shift(cluster, shift);

            // Synchronize styles (one cluster can be covered by few styles)
            Block* currentStyle = fTextStyles.begin();
            while (!cluster->startsIn(currentStyle->fRange)) {
                currentStyle++;
                SkASSERT(currentStyle != fTextStyles.end());
            }

            SkASSERT(!currentStyle->fStyle.isPlaceholder());

            // Process word spacing
            if (currentStyle->fStyle.getWordSpacing() != 0) {
                if (cluster->isWhitespaceBreak() && cluster->isSoftBreak()) {
                    if (!soFarWhitespacesOnly) {
                        lastSpaceCluster = cluster;
                        wordSpacingPending = true;
                    }
#ifdef ENABLE_TEXT_ENHANCE
                } else if (wordSpacingPending &&
                    (!paragraphStyle().getDisableSpacingForControlChar() ||
                     !codeUnitHasProperty(cluster->textRange().start, SkUnicode::CodeUnitFlags::kControl))) {
#else
                } else if (wordSpacingPending) {
#endif
                    SkScalar spacing = currentStyle->fStyle.getWordSpacing();
                    if (cluster->fRunIndex != lastSpaceCluster->fRunIndex) {
                        // If the last space cluster belongs to the previous run
                        // we have to extend that cluster and that run
                        lastSpaceCluster->run().addSpacesAtTheEnd(spacing, lastSpaceCluster);
                        lastSpaceCluster->run().extend(lastSpaceCluster, spacing);
                    } else {
                        run.addSpacesAtTheEnd(spacing, lastSpaceCluster);
                    }
                    run.shift(cluster, spacing);
                    shift += spacing;
                    wordSpacingPending = false;
                }
            }
            // Process letter spacing
#ifdef ENABLE_TEXT_ENHANCE
            if (currentStyle->fStyle.getLetterSpacing() != 0 &&
                (!paragraphStyle().getDisableSpacingForControlChar() ||
                 !codeUnitHasProperty(cluster->textRange().start, SkUnicode::CodeUnitFlags::kControl))) {
#else
            if (currentStyle->fStyle.getLetterSpacing() != 0) {
#endif
                shift += run.addSpacesEvenly(currentStyle->fStyle.getLetterSpacing(), cluster);
            }

            if (soFarWhitespacesOnly && !cluster->isWhitespaceBreak()) {
                soFarWhitespacesOnly = false;
            }
        });
    }
}

#ifdef ENABLE_TEXT_ENHANCE
void ParagraphImpl::buildClusterPlaceholder(Run& run, size_t runIndex)
{
    if (run.isPlaceholder()) {
        // Add info to cluster indexes table (text -> cluster)
        for (auto i = run.textRange().start; i < run.textRange().end; ++i) {
          fClustersIndexFromCodeUnit[i] = fClusters.size();
        }
        // There are no glyphs but we want to have one cluster
        fClusters.emplace_back(this, runIndex, 0ul, 1ul, this->text(run.textRange()),
            run.advance().fX, run.advance().fY);
        fCodeUnitProperties[run.textRange().start] |= SkUnicode::CodeUnitFlags::kSoftLineBreakBefore;
        fCodeUnitProperties[run.textRange().end] |= SkUnicode::CodeUnitFlags::kSoftLineBreakBefore;
    } else {
        // Walk through the glyph in the direction of input text
        run.iterateThroughClustersInTextOrder([&run, runIndex, this](size_t glyphStart,
            size_t glyphEnd, size_t charStart, size_t charEnd, SkScalar width, SkScalar height) {
            SkASSERT(charEnd >= charStart);
            // Add info to cluster indexes table (text -> cluster)
            for (auto i = charStart; i < charEnd; ++i) {
              fClustersIndexFromCodeUnit[i] = fClusters.size();
            }
            SkSpan<const char> text(fText.c_str() + charStart, charEnd - charStart);
            fClusters.emplace_back(this, runIndex, glyphStart, glyphEnd, text, width, height);
            fCodeUnitProperties[charStart] |= SkUnicode::CodeUnitFlags::kGlyphClusterStart;
        });
    }
}
#endif

// Clusters in the order of the input text
void ParagraphImpl::buildClusterTable()
{
    // It's possible that one grapheme includes few runs; we cannot handle it
    // so we break graphemes by the runs instead
    // It's not the ideal solution and has to be revisited later
    int cluster_count = 1;
    for (auto& run : fRuns) {
        cluster_count += run.isPlaceholder() ? 1 : run.size();
        fCodeUnitProperties[run.fTextRange.start] |= SkUnicode::CodeUnitFlags::kGraphemeStart;
        fCodeUnitProperties[run.fTextRange.start] |= SkUnicode::CodeUnitFlags::kGlyphClusterStart;
    }
    if (!fRuns.empty()) {
        fCodeUnitProperties[fRuns.back().textRange().end] |= SkUnicode::CodeUnitFlags::kGraphemeStart;
        fCodeUnitProperties[fRuns.back().textRange().end] |= SkUnicode::CodeUnitFlags::kGlyphClusterStart;
    }
    fClusters.reserve_exact(fClusters.size() + cluster_count);

#ifdef ENABLE_TEXT_ENHANCE
    BorderMarkState borderMarkState;
    borderMarkState.valid = !fTextStyles.empty();
    fHasBorderClusters = false;
#endif

    // Walk through all the run in the direction of input text
    for (auto& run : fRuns) {
        auto runIndex = run.index();
        auto runStart = fClusters.size();
        if (run.isPlaceholder()) {
            // Add info to cluster indexes table (text -> cluster)
            for (auto i = run.textRange().start; i < run.textRange().end; ++i) {
              fClustersIndexFromCodeUnit[i] = fClusters.size();
            }
            // There are no glyphs but we want to have one cluster
            fClusters.emplace_back(this, runIndex, 0ul, 1ul, this->text(run.textRange()), run.advance().fX, run.advance().fY);
#ifdef ENABLE_TEXT_ENHANCE
            markClusterBorder(fClusters.back(), run, borderMarkState);
#endif
            fCodeUnitProperties[run.textRange().start] |= SkUnicode::CodeUnitFlags::kSoftLineBreakBefore;
            fCodeUnitProperties[run.textRange().end] |= SkUnicode::CodeUnitFlags::kSoftLineBreakBefore;
        } else {
            // Walk through the glyph in the direction of input text
#ifdef ENABLE_TEXT_ENHANCE
            run.iterateThroughClustersInTextOrder(
                [&run, &borderMarkState, runIndex, this](size_t glyphStart,
                                                         size_t glyphEnd,
                                                         size_t charStart,
                                                         size_t charEnd,
                                                         SkScalar width,
                                                         SkScalar height) {
#else
            run.iterateThroughClustersInTextOrder([runIndex, this](size_t glyphStart,
                                                                   size_t glyphEnd,
                                                                   size_t charStart,
                                                                   size_t charEnd,
                                                                   SkScalar width,
                                                                   SkScalar height) {
#endif
                SkASSERT(charEnd >= charStart);
                // Add info to cluster indexes table (text -> cluster)
                for (auto i = charStart; i < charEnd; ++i) {
                  fClustersIndexFromCodeUnit[i] = fClusters.size();
                }
                SkSpan<const char> text(fText.c_str() + charStart, charEnd - charStart);
                fClusters.emplace_back(this, runIndex, glyphStart, glyphEnd, text, width, height);
#ifdef ENABLE_TEXT_ENHANCE
                markClusterBorder(fClusters.back(), run, borderMarkState);
#endif
                fCodeUnitProperties[charStart] |= SkUnicode::CodeUnitFlags::kGlyphClusterStart;
            });
        }
        fCodeUnitProperties[run.textRange().start] |= SkUnicode::CodeUnitFlags::kGlyphClusterStart;

        run.setClusterRange(runStart, fClusters.size());
        fMaxIntrinsicWidth += run.advance().fX;
    }
    fClustersIndexFromCodeUnit[fText.size()] = fClusters.size();
    fClusters.emplace_back(this, EMPTY_RUN, 0, 0, this->text({fText.size(), fText.size()}), 0, 0);
}

#ifdef ENABLE_TEXT_ENHANCE
// Marks a freshly created cluster with the effective border width of its block's RectStyle
// and a border-box segment id: a maximal run of adjacent clusters in one styleId + RectStyle
// group, matching TextLine::paintRoundRectGroup merging. A cluster covered by several blocks
// follows the block at its start (initLimitHeightParam precedent). Also raises the owning
// run's border width to the maximum of its clusters for line-height reservation. Called at
// cluster creation inside buildClusterTable so border state is settled at birth and no
// second pass over the cluster table is needed. The trailing sentinel cluster is created
// after the creation loop and therefore stays unmarked.
void ParagraphImpl::markClusterBorder(Cluster& cluster, Run& run, BorderMarkState& state) {
    if (!state.valid) {
        return;
    }
    while (state.blockIndex + 1 < fTextStyles.size() &&
           fTextStyles[state.blockIndex + 1].fRange.start <= cluster.textRange().start) {
        ++state.blockIndex;
    }
    const TextStyle& style = fTextStyles[state.blockIndex].fStyle;
    const RectStyle& rect = style.getBackgroundRect();
    const bool hasBorder = rect.borderWidth > 0;
    if (hasBorder) {
        fHasBorderClusters = true;
        const bool sameGroup =
                state.prevHasBorder && style.getStyleId() == state.prevStyleId && rect == state.prevRect;
        if (!sameGroup) {
            ++state.segmentId;
        }
        cluster.setBorderWidth(rect.borderWidth);
        cluster.setBorderSegmentId(state.segmentId);
        run.setBorderWidth(std::fmax(run.borderWidth(), rect.borderWidth));
    }
    state.prevHasBorder = hasBorder;
    state.prevStyleId = style.getStyleId();
    state.prevRect = rect;
}

// Attempts the shaping fast path: whitelisted characters only, exactly one
// placeholder, at most one LTR bidi region. On success the runs and the
// cluster table are complete and the caller must not shape again. On failure
// (or ineligibility) any partially shaped runs are rolled back and the shaper
// is reset so the caller can fall back to harfbuzz.
bool ParagraphImpl::tryShapeFastPath(OneLineShaper& oneLineShaper) {
    if (fPlaceholders.size() != 1 || fBidiRegions.size() > 1) {
        return false;
    }
    uint8_t bidiLevel = fBidiRegions.empty() ? 0 : fBidiRegions[0].level;
    auto blockRange = this->findAllBlocks(TextRange(0, fText.size()));
    // The fast path only supports LTR (even bidi level); RTL and the empty
    // block range (no style covers the text) fall through to harfbuzz.
    if (bidiLevel % 2 != 0 || blockRange.start >= fTextStyles.size()) {
        return false;
    }
    SkSpan<Block> blocks(this->blocks(blockRange));
    std::vector<FastPathSegment> segments;
    if (blocks.empty() || !this->collectFastPathSegments(blocks, segments)) {
        return false;
    }

    const int runsBeforeFastPath = fRuns.size();
    const int fontSwitchesBeforeFastPath = fFontSwitches.size();
    fRuns.reserve(fRuns.size() + static_cast<int>(segments.size()));

    SkScalar advanceX = 0;
    bool fastPathSuccess = true;
    for (const auto& segment : segments) {
        if (!oneLineShaper.shapeFastPath(segment, bidiLevel, advanceX)) {
            fastPathSuccess = false;
            break;
        }
    }

    if (fastPathSuccess && oneLineShaper.unresolvedGlyphs() == 0) {
        fUnresolvedGlyphs = oneLineShaper.unresolvedGlyphs();
        this->applySpacingAndBuildClusterTable();
        return true;
    }

    // Roll back the partially shaped fast path runs before falling back to harfbuzz
    fRuns.pop_back_n(fRuns.size() - runsBeforeFastPath);
    fFontSwitches.pop_back_n(fFontSwitches.size() - fontSwitchesBeforeFastPath);
    oneLineShaper = OneLineShaper(this);
    return false;
}
#endif

bool ParagraphImpl::shapeTextIntoEndlessLine() {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
#endif
    if (fText.size() == 0) {
        return false;
    }

    fUnresolvedCodepoints.clear();
    fFontSwitches.clear();

    OneLineShaper oneLineShaper(this);

#ifdef ENABLE_TEXT_ENHANCE
    if (this->tryShapeFastPath(oneLineShaper)) {
        TEXT_LOGD("Use quick shape.");
        return true;
    } else {
        TEXT_LOGD("Use standard shape.");
    }
#endif

    auto result = oneLineShaper.shape();
    fUnresolvedGlyphs = oneLineShaper.unresolvedGlyphs();

    this->applySpacingAndBuildClusterTable();

    return result;
}

#ifdef ENABLE_TEXT_ENHANCE
void ParagraphImpl::setIndents(const std::vector<SkScalar>& indents)
{
    fHeadIndents = std::vector<double>{indents.begin(), indents.end()};
    fParagraphStyle.setHeadIndents(fHeadIndents);
}

void ParagraphImpl::initIndentsFromStyle()
{
    fFirstLineIndent = fParagraphStyle.getFirstLineIndent();
    fTailIndents = fParagraphStyle.getTailIndents();
    fHeadIndents = fParagraphStyle.getHeadIndents();
    fParagraphStartLines.clear();
    fParagraphStartLines.push_back(0);
}

bool ParagraphImpl::isParagraphFirstLine(size_t lineIndex) const
{
    return std::binary_search(fParagraphStartLines.begin(),
                              fParagraphStartLines.end(),
                              lineIndex);
}

bool ParagraphImpl::hasLegalHeadIndents()
{
    for (float indent: fHeadIndents) {
        if (SkScalarNearlyZero(indent)) {
            continue;
        }
        return true;
    }
    return false;
}

SkScalar ParagraphImpl::detectIndents(size_t index)
{
    // Priority 1: first line indent (highest priority)
    if (fFirstLineIndent >= 0 && isParagraphFirstLine(index)) {
        return fFirstLineIndent;
    }

    // Priority 2: left indent array
    if (!fHeadIndents.empty()) {
        if (index < fHeadIndents.size()) {
            return fHeadIndents[index];
        }
        return fHeadIndents.back();
    }

    return 0.0;
}

SkScalar ParagraphImpl::detectTailIndents(size_t index)
{
    if (fTailIndents.empty()) {
        return 0.0;
    }
    if (index < fTailIndents.size()) {
        return fTailIndents[index];
    }
    return fTailIndents.back();
}

void ParagraphImpl::positionShapedTextIntoLine(SkScalar maxWidth) {
    resetAutoSpacing();
    // This is a short version of a line breaking when we know that:
    // 1. We have only one line of text
    // 2. It's shaped into a single run
    // 3. There are no placeholders
    // 4. There are no linebreaks (which will format text into multiple lines)
    // 5. There are no whitespaces so the minIntrinsicWidth=maxIntrinsicWidth
    // (To think about that, the last condition is not quite right;
    // we should calculate minIntrinsicWidth by soft line breaks.
    // However, it's how it's done in Flutter now)
    auto& run = this->fRuns[0];
    auto advance = run.advance();
    auto textRange = TextRange(0, this->text().size());
    auto textExcludingSpaces = TextRange(0, fTrailingSpaces);
    InternalLineMetrics metrics(strutForceHeight() && strutEnabled());
    metrics.add(&run);
    auto disableFirstAscent = this->paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableFirstAscent;
    auto disableLastDescent = this->paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableLastDescent;
    if (disableFirstAscent) {
        metrics.fAscent = metrics.fRawAscent;
    }
    if (disableLastDescent) {
        metrics.fDescent = metrics.fRawDescent;
    }
    if (this->strutEnabled()) {
        this->strutMetrics().updateLineMetrics(metrics);
    }
    includeFontPadding(true, true, metrics, textRange);
    ClusterIndex trailingSpaces = fClusters.size();
    do {
        --trailingSpaces;
        auto& cluster = fClusters[trailingSpaces];
        if (!cluster.isWhitespaceBreak()) {
            ++trailingSpaces;
            break;
        }
        advance.fX -= cluster.width();
    } while (trailingSpaces != 0);

    advance.fY = metrics.height();
    if (this->paragraphStyle().getLineSpacing() > 0 && !disableLastDescent) {
        advance.fY += this->paragraphStyle().getLineSpacing();
    }
    SkScalar heightWithParagraphSpacing = advance.fY;
    if (this->paragraphStyle().getIsEndAddParagraphSpacing() &&
        this->paragraphStyle().getParagraphSpacing() > 0) {
        heightWithParagraphSpacing += this->paragraphStyle().getParagraphSpacing();
    }
    if (fUseLayoutConstraints && heightWithParagraphSpacing > fConstraintsHeight) {
        return;
    }
    auto clusterRange = ClusterRange(0, trailingSpaces);
    auto clusterRangeWithGhosts = ClusterRange(0, this->clusters().size() - 1);
    SkScalar offsetX = this->detectIndents(0);
    auto& line = this->addLine(SkPoint::Make(offsetX, 0), advance, textExcludingSpaces, textRange, textRange,
        clusterRange, clusterRangeWithGhosts, run.advance().x(), metrics);
    auto spacing = line.autoSpacing();
    auto longestLine = std::max(run.advance().fX, advance.fX) + spacing;
    setSize(heightWithParagraphSpacing, maxWidth, longestLine);
    SkScalar endIndent = detectTailIndents(0);
    setLongestLineWithIndent(longestLine + offsetX + endIndent);
    setIntrinsicSize(run.advance().fX, advance.fX,
        fLines.empty() ? fEmptyMetrics.alphabeticBaseline() : fLines.front().alphabeticBaseline(),
        fLines.empty() ? fEmptyMetrics.ideographicBaseline() : fLines.front().ideographicBaseline(),
        false);
}

void ParagraphImpl::breakShapedTextIntoLines(SkScalar maxWidth) {
    TEXT_TRACE_FUNC();
    resetAutoSpacing();
    TextWrapper textWrapper;
    textWrapper.breakTextIntoLines(
            this,
            maxWidth,
            [&](TextRange textExcludingSpaces,
                TextRange text,
                TextRange textWithNewlines,
                ClusterRange clusters,
                ClusterRange clustersWithGhosts,
                SkScalar widthWithSpaces,
                size_t startPos,
                size_t endPos,
                SkVector offset,
                SkVector advance,
                InternalLineMetrics metrics,
                bool addEllipsis,
                SkScalar indent,
                SkScalar noIndentWidth) {
                // TODO: Take in account clipped edges
                auto& line = this->addLine(offset, advance, textExcludingSpaces, text, textWithNewlines,
                    clusters, clustersWithGhosts, widthWithSpaces, metrics);
                line.autoSpacing();
                if (addEllipsis) {
                    switch (this->paragraphStyle().getEllipsisMod()) {
                        case EllipsisModal::TAIL:
                            line.createTailEllipsis(noIndentWidth, this->getEllipsis(), true, this->getWordBreakType());
                            break;
                        case EllipsisModal::HEAD:
                        case EllipsisModal::MULTILINE_HEAD:
                            line.createHeadEllipsis(noIndentWidth, this->getEllipsis(),
                                fParagraphStyle.getEllipsisMod());
                            break;
                        case EllipsisModal::MIDDLE:
                        case EllipsisModal::MULTILINE_MIDDLE:
                            line.createMiddleEllipsis(noIndentWidth, this->getEllipsis());
                            break;
                        default:
                            break;
                    }
                } else if (textWrapper.brokeLineWithHyphen()
                           || ((clusters.end == clustersWithGhosts.end) && (clusters.end >= 1)
                               && (clusters.end < this->fUnicodeText.size())
                               && (this->fUnicodeText[clusters.end - 1] == 0xad))) { // 0xad represents a soft hyphen
                    line.setBreakWithHyphen(true);
                }
                auto longestLine = std::max(line.width(), line.widthWithEllipsisSpaces());
                fLongestLine = std::max(fLongestLine, longestLine);
                fLongestLineWithIndent = std::max(fLongestLineWithIndent, longestLine + indent);
            });
    setSize(textWrapper.height(), maxWidth, fLongestLine);
    setIntrinsicSize(textWrapper.maxIntrinsicWidth(), textWrapper.minIntrinsicWidth(),
        fLines.empty() ? fEmptyMetrics.alphabeticBaseline() : fLines.front().alphabeticBaseline(),
        fLines.empty() ? fEmptyMetrics.ideographicBaseline() : fLines.front().ideographicBaseline(),
        textWrapper.exceededMaxLines());
}
#else
void ParagraphImpl::breakShapedTextIntoLines(SkScalar maxWidth) {

    if (!fHasLineBreaks &&
        !fHasWhitespacesInside &&
        fPlaceholders.size() == 1 &&
        fRuns.size() == 1 && fRuns[0].fAdvance.fX <= maxWidth) {
        // This is a short version of a line breaking when we know that:
        // 1. We have only one line of text
        // 2. It's shaped into a single run
        // 3. There are no placeholders
        // 4. There are no linebreaks (which will format text into multiple lines)
        // 5. There are no whitespaces so the minIntrinsicWidth=maxIntrinsicWidth
        // (To think about that, the last condition is not quite right;
        // we should calculate minIntrinsicWidth by soft line breaks.
        // However, it's how it's done in Flutter now)
        auto& run = this->fRuns[0];
        auto advance = run.advance();
        auto textRange = TextRange(0, this->text().size());
        auto textExcludingSpaces = TextRange(0, fTrailingSpaces);
        InternalLineMetrics metrics(this->strutForceHeight());
        metrics.add(&run);
        auto disableFirstAscent = this->paragraphStyle().getTextHeightBehavior() &
                                  TextHeightBehavior::kDisableFirstAscent;
        auto disableLastDescent = this->paragraphStyle().getTextHeightBehavior() &
                                  TextHeightBehavior::kDisableLastDescent;
        if (disableFirstAscent) {
            metrics.fAscent = metrics.fRawAscent;
        }
        if (disableLastDescent) {
            metrics.fDescent = metrics.fRawDescent;
        }
        if (this->strutEnabled()) {
            this->strutMetrics().updateLineMetrics(metrics);
        }
        ClusterIndex trailingSpaces = fClusters.size();
        do {
            --trailingSpaces;
            auto& cluster = fClusters[trailingSpaces];
            if (!cluster.isWhitespaceBreak()) {
                ++trailingSpaces;
                break;
            }
            advance.fX -= cluster.width();
        } while (trailingSpaces != 0);

        advance.fY = metrics.height();
        auto clusterRange = ClusterRange(0, trailingSpaces);
        auto clusterRangeWithGhosts = ClusterRange(0, this->clusters().size() - 1);
        this->addLine(SkPoint::Make(0, 0), advance,
                      textExcludingSpaces, textRange, textRange,
                      clusterRange, clusterRangeWithGhosts, run.advance().x(),
                      metrics);

        fLongestLine = nearlyZero(advance.fX) ? run.advance().fX : advance.fX;
        fHeight = advance.fY;
        fWidth = maxWidth;
        fMaxIntrinsicWidth = run.advance().fX;
        fMinIntrinsicWidth = advance.fX;
        fAlphabeticBaseline = fLines.empty() ? fEmptyMetrics.alphabeticBaseline() : fLines.front().alphabeticBaseline();
        fIdeographicBaseline = fLines.empty() ? fEmptyMetrics.ideographicBaseline() : fLines.front().ideographicBaseline();
        fExceededMaxLines = false;
        return;
    }

    TextWrapper textWrapper;
    textWrapper.breakTextIntoLines(
            this,
            maxWidth,
            [&](TextRange textExcludingSpaces,
                TextRange text,
                TextRange textWithNewlines,
                ClusterRange clusters,
                ClusterRange clustersWithGhosts,
                SkScalar widthWithSpaces,
                size_t startPos,
                size_t endPos,
                SkVector offset,
                SkVector advance,
                InternalLineMetrics metrics,
                bool addEllipsis) {
                // TODO: Take in account clipped edges
                auto& line = this->addLine(offset, advance, textExcludingSpaces, text, textWithNewlines, clusters, clustersWithGhosts, widthWithSpaces, metrics);
                if (addEllipsis) {
                    line.createEllipsis(maxWidth, this->getEllipsis(), true);
                }
                fLongestLine = std::max(fLongestLine, nearlyZero(line.width()) ? widthWithSpaces : line.width());
            });

    fHeight = textWrapper.height();
    fWidth = maxWidth;
    fMaxIntrinsicWidth = textWrapper.maxIntrinsicWidth();
    fMinIntrinsicWidth = textWrapper.minIntrinsicWidth();
    fAlphabeticBaseline = fLines.empty() ? fEmptyMetrics.alphabeticBaseline() : fLines.front().alphabeticBaseline();
    fIdeographicBaseline = fLines.empty() ? fEmptyMetrics.ideographicBaseline() : fLines.front().ideographicBaseline();
    fExceededMaxLines = textWrapper.exceededMaxLines();
}
#endif

void ParagraphImpl::formatLines(SkScalar maxWidth) {
#ifdef ENABLE_TEXT_ENHANCE
    TEXT_TRACE_FUNC();
#endif
    auto effectiveAlign = fParagraphStyle.effective_align();
    const bool isLeftAligned = effectiveAlign == TextAlign::kLeft
        || (effectiveAlign == TextAlign::kJustify && fParagraphStyle.getTextDirection() == TextDirection::kLtr);

    if (!SkIsFinite(maxWidth) && !isLeftAligned) {
        // Special case: clean all text in case of maxWidth == INF & align != left
        // We had to go through shaping though because we need all the measurement numbers
        fLines.clear();
        return;
    }

#ifdef ENABLE_TEXT_ENHANCE
    size_t iLineNumber = 0;
    for (auto& line : fLines) {
        SkScalar noIndentWidth = maxWidth - detectIndents(iLineNumber) - detectTailIndents(iLineNumber);
        iLineNumber++;
        if (fParagraphStyle.getTextDirection() == TextDirection::kRtl) {
            line.setLineOffsetX(0);
        }
        line.format(effectiveAlign, noIndentWidth, this->paragraphStyle().getEllipsisMod());

        if (paragraphStyle().getVerticalAlignment() != TextVerticalAlign::BASELINE) {
            line.applyVerticalShift();
        }
    }
#else
    for (auto& line : fLines) {
        line.format(effectiveAlign, maxWidth);
    }
#endif
}

#ifdef ENABLE_TEXT_ENHANCE
void ParagraphImpl::resolveStrut() {
    auto strutStyle = this->paragraphStyle().getStrutStyle();
    if (!strutStyle.getStrutEnabled() || strutStyle.getFontSize() < 0) {
        return;
    }

    auto typefaces = fFontCollection->findTypefaces(strutStyle.getFontFamilies(),
        strutStyle.getFontStyle(), std::nullopt);
    if (typefaces.empty()) {
        SkDEBUGF("Could not resolve strut font\n");
        return;
    }

    RSFont font(typefaces.front(), strutStyle.getFontSize(), 1, 0);
    RSFontMetrics metrics;
    RSFont compressFont = font;
    scaleFontWithCompressionConfig(compressFont, ScaleOP::COMPRESS);
    compressFont.GetMetrics(&metrics);
    metricsIncludeFontPadding(&metrics, font);

    if (strutStyle.getHeightOverride()) {
        auto strutHeight = metrics.fDescent - metrics.fAscent;
        auto strutMultiplier = strutStyle.getHeight() * strutStyle.getFontSize();
        fStrutMetrics = InternalLineMetrics(
            (metrics.fAscent / strutHeight) * strutMultiplier,
            (metrics.fDescent / strutHeight) * strutMultiplier,
                strutStyle.getLeading() < 0 ? 0 : strutStyle.getLeading() * strutStyle.getFontSize(),
            metrics.fAscent, metrics.fDescent, metrics.fLeading);
    } else {
        fStrutMetrics = InternalLineMetrics(
                metrics.fAscent,
                metrics.fDescent,
                strutStyle.getLeading() < 0 ? 0 : strutStyle.getLeading() * strutStyle.getFontSize());
    }
    fStrutMetrics.setForceStrut(this->paragraphStyle().getStrutStyle().getForceStrutHeight());
}
#else
void ParagraphImpl::resolveStrut() {
    auto strutStyle = this->paragraphStyle().getStrutStyle();
    if (!strutStyle.getStrutEnabled() || strutStyle.getFontSize() < 0) {
        return;
    }

    std::vector<sk_sp<SkTypeface>> typefaces = fFontCollection->findTypefaces(strutStyle.getFontFamilies(),
        strutStyle.getFontStyle(), std::nullopt);
    if (typefaces.empty()) {
        SkDEBUGF("Could not resolve strut font\n");
        return;
    }

    SkFont font(typefaces.front(), strutStyle.getFontSize());
    SkFontMetrics metrics;
    font.getMetrics(&metrics);
    const SkScalar strutLeading = strutStyle.getLeading() < 0 ? 0 : strutStyle.getLeading() * strutStyle.getFontSize();

    if (strutStyle.getHeightOverride()) {
        SkScalar strutAscent = 0.0f;
        SkScalar strutDescent = 0.0f;
        // The half leading flag doesn't take effect unless there's height override.
        if (strutStyle.getHalfLeading()) {
            const auto occupiedHeight = metrics.fDescent - metrics.fAscent;
            auto flexibleHeight = strutStyle.getHeight() * strutStyle.getFontSize() - occupiedHeight;
            // Distribute the flexible height evenly over and under.
            flexibleHeight /= 2;
            strutAscent = metrics.fAscent - flexibleHeight;
            strutDescent = metrics.fDescent + flexibleHeight;
        } else {
            const SkScalar strutMetricsHeight = metrics.fDescent - metrics.fAscent + metrics.fLeading;
            const auto strutHeightMultiplier = strutMetricsHeight == 0
              ? strutStyle.getHeight()
              : strutStyle.getHeight() * strutStyle.getFontSize() / strutMetricsHeight;
            strutAscent = metrics.fAscent * strutHeightMultiplier;
            strutDescent = metrics.fDescent * strutHeightMultiplier;
        }
        fStrutMetrics = InternalLineMetrics(
            strutAscent,
            strutDescent,
            strutLeading,
            metrics.fAscent, metrics.fDescent, metrics.fLeading);
    } else {
        fStrutMetrics = InternalLineMetrics(
                metrics.fAscent,
                metrics.fDescent,
                strutLeading);
    }
    fStrutMetrics.setForceStrut(this->paragraphStyle().getStrutStyle().getForceStrutHeight());
}
#endif

BlockRange ParagraphImpl::findAllBlocks(TextRange textRange) {
    BlockIndex begin = EMPTY_BLOCK;
    BlockIndex end = EMPTY_BLOCK;
    for (int index = 0; index < fTextStyles.size(); ++index) {
        auto& block = fTextStyles[index];
        if (block.fRange.end <= textRange.start) {
            continue;
        }
        if (block.fRange.start >= textRange.end) {
            break;
        }
        if (begin == EMPTY_BLOCK) {
            begin = index;
        }
        end = index;
    }

    if (begin == EMPTY_INDEX || end == EMPTY_INDEX) {
        // It's possible if some text is not covered with any text style
        // Not in Flutter but in direct use of SkParagraph
        return EMPTY_RANGE;
    }

    return { begin, end + 1 };
}

TextLine& ParagraphImpl::addLine(SkVector offset,
                                 SkVector advance,
                                 TextRange textExcludingSpaces,
                                 TextRange text,
                                 TextRange textIncludingNewLines,
                                 ClusterRange clusters,
                                 ClusterRange clustersWithGhosts,
                                 SkScalar widthWithSpaces,
                                 InternalLineMetrics sizes) {
    // Define a list of styles that covers the line
#ifdef ENABLE_TEXT_ENHANCE
    auto blocks = findAllBlocks(textIncludingNewLines);
#else
    auto blocks = findAllBlocks(textExcludingSpaces);
#endif
    return fLines.emplace_back(this, offset, advance, blocks,
                               textExcludingSpaces, text, textIncludingNewLines,
                               clusters, clustersWithGhosts, widthWithSpaces, sizes);
}

#ifdef ENABLE_TEXT_ENHANCE
TextBox ParagraphImpl::getEmptyTextRect(RectHeightStyle rectHeightStyle) const
{
    // get textStyle to calculate text box when text is empty(reference to ParagraphImpl::computeEmptyMetrics())
    bool emptyParagraph = fRuns.empty();
    TextStyle textStyle = paragraphStyle().getTextStyle();
    if (emptyParagraph && !fTextStyles.empty()) {
        textStyle = fTextStyles.back().fStyle;
    }

    // calculate text box(reference to TextLine::getRectsForRange(), switch(rectHeightStyle))
    TextBox box(SkRect::MakeXYWH(0, 0, 0, fHeight), fParagraphStyle.getTextDirection());
    auto verticalShift = fEmptyMetrics.rawAscent() - fEmptyMetrics.ascent();
    switch (rectHeightStyle) {
        case RectHeightStyle::kTight:
            if (textStyle.getHeightOverride() && textStyle.getHeight() > 0) {
                const auto effectiveBaseline = fEmptyMetrics.baseline() + fEmptyMetrics.delta();
                box.rect.fTop = effectiveBaseline + fEmptyMetrics.rawAscent();
                box.rect.fBottom = effectiveBaseline + fEmptyMetrics.rawDescent();
            }
            return box;
        case RectHeightStyle::kMax:
            box.rect.fBottom = fHeight;
            box.rect.fTop = fEmptyMetrics.delta();
            return box;
        case RectHeightStyle::kIncludeLineSpacingMiddle:
        case RectHeightStyle::kIncludeLineSpacingTop:
        case RectHeightStyle::kIncludeLineSpacingBottom:
            box.rect.fBottom = fHeight;
            box.rect.fTop = fEmptyMetrics.delta() + verticalShift;
            return box;
        case RectHeightStyle::kStrut:
            if (fParagraphStyle.getStrutStyle().getStrutEnabled() &&
                fParagraphStyle.getStrutStyle().getFontSize() > 0) {
                auto baseline = fEmptyMetrics.baseline();
                box.rect.fTop = baseline + fStrutMetrics.ascent();
                box.rect.fBottom = baseline + fStrutMetrics.descent();
            }
            return box;
        default:
            return box;
    }
}
#endif

// Returns a vector of bounding boxes that enclose all text between
// start and end glyph indexes, including start and excluding end
std::vector<TextBox> ParagraphImpl::getRectsForRange(unsigned start,
                                                     unsigned end,
                                                     RectHeightStyle rectHeightStyle,
                                                     RectWidthStyle rectWidthStyle) {
    std::vector<TextBox> results;
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "getRectsForRange");
    if (fText.isEmpty() || fState < kShaped) {
#else
    if (fText.isEmpty()) {
#endif
        if (start == 0 && end > 0) {
            // On account of implied "\n" that is always at the end of the text
            //SkDebugf("getRectsForRange(%d, %d): %f\n", start, end, fHeight);
#ifdef ENABLE_TEXT_ENHANCE
            results.emplace_back(getEmptyTextRect(rectHeightStyle));
#else
            results.emplace_back(SkRect::MakeXYWH(0, 0, 0, fHeight), fParagraphStyle.getTextDirection());
#endif
        }
        return results;
    }

    this->ensureUTF16Mapping();

    if (start >= end || start > SkToSizeT(fUTF8IndexForUTF16Index.size()) || end == 0) {
        return results;
    }

    // Adjust the text to grapheme edges
    // Apparently, text editor CAN move inside graphemes but CANNOT select a part of it.
    // I don't know why - the solution I have here returns an empty box for every query that
    // does not contain an end of a grapheme.
    // Once a cursor is inside a complex grapheme I can press backspace and cause trouble.
    // To avoid any problems, I will not allow any selection of a part of a grapheme.
    // One flutter test fails because of it but the editing experience is correct
    // (although you have to press the cursor many times before it moves to the next grapheme).
    TextRange text(fText.size(), fText.size());
    // TODO: This is probably a temp change that makes SkParagraph work as TxtLib
    //  (so we can compare the results). We now include in the selection box only the graphemes
    //  that belongs to the given [start:end) range entirely (not the ones that intersect with it)
    if (start < SkToSizeT(fUTF8IndexForUTF16Index.size())) {
        auto utf8 = fUTF8IndexForUTF16Index[start];
        // If start points to a trailing surrogate, skip it
        if (start > 0 && fUTF8IndexForUTF16Index[start - 1] == utf8) {
            utf8 = fUTF8IndexForUTF16Index[start + 1];
        }
        text.start = this->findNextGraphemeBoundary(utf8);
    }
    if (end < SkToSizeT(fUTF8IndexForUTF16Index.size())) {
        auto utf8 = this->findPreviousGraphemeBoundary(fUTF8IndexForUTF16Index[end]);
        text.end = utf8;
    }
    //SkDebugf("getRectsForRange(%d,%d) -> (%d:%d)\n", start, end, text.start, text.end);
    for (auto& line : fLines) {
        auto lineText = line.textWithNewlines();
#ifdef ENABLE_TEXT_ENHANCE
        lineText = textRangeMergeBtoA(lineText, line.getTextRangeReplacedByEllipsis());
#endif
        auto intersect = lineText * text;
        if (intersect.empty() && lineText.start != text.start) {
            continue;
        }

        line.getRectsForRange(intersect, rectHeightStyle, rectWidthStyle, results);
    }
/*
    SkDebugf("getRectsForRange(%d, %d)\n", start, end);
    for (auto& r : results) {
        r.rect.fLeft = littleRound(r.rect.fLeft);
        r.rect.fRight = littleRound(r.rect.fRight);
        r.rect.fTop = littleRound(r.rect.fTop);
        r.rect.fBottom = littleRound(r.rect.fBottom);
        SkDebugf("[%f:%f * %f:%f]\n", r.rect.fLeft, r.rect.fRight, r.rect.fTop, r.rect.fBottom);
    }
*/
    return results;
}

std::vector<TextBox> ParagraphImpl::getRectsForPlaceholders() {
  std::vector<TextBox> boxes;
#ifdef ENABLE_TEXT_ENHANCE
  crashdump::ParagraphScope crashScope(this, "getRectsForPlaceholders");
  // this method should not be called before kshaped
    if (fText.isEmpty() || fState < kShaped) {
#else
    if (fText.isEmpty()) {
#endif
       return boxes;
  }
  if (fPlaceholders.size() == 1) {
       // We always have one fake placeholder
       return boxes;
  }
  for (auto& line : fLines) {
      line.getRectsForPlaceholders(boxes);
  }
  /*
  SkDebugf("getRectsForPlaceholders('%s'): %d\n", fText.c_str(), boxes.size());
  for (auto& r : boxes) {
      r.rect.fLeft = littleRound(r.rect.fLeft);
      r.rect.fRight = littleRound(r.rect.fRight);
      r.rect.fTop = littleRound(r.rect.fTop);
      r.rect.fBottom = littleRound(r.rect.fBottom);
      SkDebugf("[%f:%f * %f:%f] %s\n", r.rect.fLeft, r.rect.fRight, r.rect.fTop, r.rect.fBottom,
               (r.direction == TextDirection::kLtr ? "left" : "right"));
  }
  */
  return boxes;
}

// TODO: Optimize (save cluster <-> codepoint connection)
PositionWithAffinity ParagraphImpl::getGlyphPositionAtCoordinate(SkScalar dx, SkScalar dy) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "getGlyphPositionAtCoordinate");
#endif
    if (fText.isEmpty()) {
        return {0, Affinity::kDownstream};
    }

    this->ensureUTF16Mapping();

    for (auto& line : fLines) {
        // Let's figure out if we can stop looking
        auto offsetY = line.offset().fY;
        if (dy >= offsetY + line.height() && &line != &fLines.back()) {
            // This line is not good enough
            continue;
        }

        // This is so far the the line vertically closest to our coordinates
        // (or the first one, or the only one - all the same)

        auto result = line.getGlyphPositionAtCoordinate(dx);
        //SkDebugf("getGlyphPositionAtCoordinate(%f, %f): %d %s\n", dx, dy, result.position,
        //   result.affinity == Affinity::kUpstream ? "up" : "down");
        return result;
    }

    return {0, Affinity::kDownstream};
}

// Finds the first and last glyphs that define a word containing
// the glyph at index offset.
// By "glyph" they mean a character index - indicated by Minikin's code
SkRange<size_t> ParagraphImpl::getWordBoundary(unsigned offset) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "getWordBoundary");
#endif
    if (fWords.empty()) {
        if (!fUnicode->getWords(fText.c_str(), fText.size(), nullptr, &fWords)) {
            return {0, 0 };
        }
    }

    int32_t start = 0;
    int32_t end = 0;
    for (size_t i = 0; i < fWords.size(); ++i) {
        auto word = fWords[i];
        if (word <= offset) {
            start = word;
            end = word;
        } else if (word > offset) {
            end = word;
            break;
        }
    }

    //SkDebugf("getWordBoundary(%d): %d - %d\n", offset, start, end);
    return { SkToU32(start), SkToU32(end) };
}

void ParagraphImpl::getLineMetrics(std::vector<LineMetrics>& metrics) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "getLineMetrics");
#endif
    metrics.clear();
    for (auto& line : fLines) {
        metrics.emplace_back(line.getMetrics());
    }
}

SkSpan<const char> ParagraphImpl::text(TextRange textRange) {
    SkASSERT(textRange.start <= fText.size() && textRange.end <= fText.size());
    auto start = fText.c_str() + textRange.start;
    return SkSpan<const char>(start, textRange.width());
}

SkSpan<Cluster> ParagraphImpl::clusters(ClusterRange clusterRange) {
    SkASSERT(clusterRange.start < SkToSizeT(fClusters.size()) &&
             clusterRange.end <= SkToSizeT(fClusters.size()));
    return SkSpan<Cluster>(&fClusters[clusterRange.start], clusterRange.width());
}

Cluster& ParagraphImpl::cluster(ClusterIndex clusterIndex) {
    SkASSERT(clusterIndex < SkToSizeT(fClusters.size()));
#ifdef ENABLE_TEXT_ENHANCE
    if (clusterIndex >= static_cast<size_t>(fClusters.size())) {
        // OHOS: dump paragraph state before the SkTArray bounds trap below
        // (crash semantics unchanged). See ParagraphCrashDump.h.
        crashdump::ReportFatalBounds("ParagraphImpl::cluster", clusterIndex,
                                     static_cast<size_t>(fClusters.size()), this);
    }
#endif
    return fClusters[clusterIndex];
}

Run& ParagraphImpl::runByCluster(ClusterIndex clusterIndex) {
    auto start = cluster(clusterIndex);
    return this->run(start.fRunIndex);
}

SkSpan<Block> ParagraphImpl::blocks(BlockRange blockRange) {
    SkASSERT(blockRange.start < SkToSizeT(fTextStyles.size()) &&
             blockRange.end <= SkToSizeT(fTextStyles.size()));
    return SkSpan<Block>(&fTextStyles[blockRange.start], blockRange.width());
}

Block& ParagraphImpl::block(BlockIndex blockIndex) {
    SkASSERT(blockIndex < SkToSizeT(fTextStyles.size()));
#ifdef ENABLE_TEXT_ENHANCE
    if (blockIndex >= static_cast<size_t>(fTextStyles.size())) {
        // OHOS: dump paragraph state before the SkTArray bounds trap below
        // (crash semantics unchanged). See ParagraphCrashDump.h.
        crashdump::ReportFatalBounds("ParagraphImpl::block", blockIndex,
                                     static_cast<size_t>(fTextStyles.size()), this);
    }
#endif
    return fTextStyles[blockIndex];
}

void ParagraphImpl::setState(InternalState state) {
    if (fState <= state) {
        fState = state;
        return;
    }

    fState = state;
    switch (fState) {
        case kUnknown:
            SkASSERT(false);
            /*
            // The text is immutable and so are all the text indexing properties
            // taken from SkUnicode
            fCodeUnitProperties.reset();
            fWords.clear();
            fBidiRegions.clear();
            fUTF8IndexForUTF16Index.reset();
            fUTF16IndexForUTF8Index.reset();
            */
            [[fallthrough]];

        case kIndexed:
            fRuns.clear();
            fClusters.clear();
            [[fallthrough]];

        case kShaped:
            fLines.clear();
            [[fallthrough]];

        case kLineBroken:
            fPicture = nullptr;
            [[fallthrough]];

        default:
            break;
    }
}

#ifdef ENABLE_TEXT_ENHANCE
void ParagraphImpl::computeEmptyMetrics() {
    // The empty metrics is used to define the height of the empty lines
    // Unfortunately, Flutter has 2 different cases for that:
    // 1. An empty line inside the text
    // 2. An empty paragraph
    // In the first case SkParagraph takes the metrics from the default paragraph style
    // In the second case it should take it from the current text style
    bool emptyParagraph = fRuns.empty();
    TextStyle textStyle = paragraphStyle().getTextStyle();
    if (emptyParagraph && !fTextStyles.empty()) {
        textStyle = fTextStyles.back().fStyle;
    }

    // Priority 1: Use fontTypefaces if provided (takes precedence over font families)
    std::shared_ptr<RSTypeface> typeface = nullptr;
    const auto& fontTypefaces = textStyle.getFontTypefaces();
    if (!fontTypefaces.empty()) {
        typeface = fontTypefaces.front();
    }

    // Priority 2: Use font families (fallback)
    if (typeface == nullptr) {
        auto typefaces = fontCollection()->findTypefaces(
            textStyle.getFontFamilies(), textStyle.getFontStyle(), textStyle.getFontArguments());
        typeface = typefaces.empty() ? nullptr : typefaces.front();
    }

    RSFont font(typeface, textStyle.getFontSize(), 1, 0);
    fEmptyMetrics = InternalLineMetrics(font, paragraphStyle().getStrutStyle().getForceStrutHeight());

    if (!paragraphStyle().getStrutStyle().getForceStrutHeight() &&
        textStyle.getHeightOverride()) {
        const auto intrinsicHeight = fEmptyMetrics.fDescent - fEmptyMetrics.fAscent + fEmptyMetrics.fLeading;
        const auto strutHeight = textStyle.getHeight() * textStyle.getFontSize();
        if (paragraphStyle().getStrutStyle().getHalfLeading()) {
            fEmptyMetrics.update(
                fEmptyMetrics.ascent(),
                fEmptyMetrics.descent(),
                fEmptyMetrics.leading() + strutHeight - intrinsicHeight);
        } else {
            const auto multiplier = strutHeight / intrinsicHeight;
            fEmptyMetrics.update(
                fEmptyMetrics.ascent() * multiplier,
                fEmptyMetrics.descent() * multiplier,
                fEmptyMetrics.leading() * multiplier);
        }
    }

    if (emptyParagraph) {
        // For an empty text we apply both TextHeightBehaviour flags
        // In case of non-empty paragraph TextHeightBehaviour flags will be applied at the appropriate place
        // We have to do it here because we skip wrapping for an empty text
        auto disableFirstAscent =
            (paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableFirstAscent) ==
            TextHeightBehavior::kDisableFirstAscent;
        auto disableLastDescent =
            (paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableLastDescent) ==
            TextHeightBehavior::kDisableLastDescent;
        fEmptyMetrics.update(
            disableFirstAscent ? fEmptyMetrics.rawAscent() : fEmptyMetrics.ascent(),
            disableLastDescent ? fEmptyMetrics.rawDescent() : fEmptyMetrics.descent(),
            fEmptyMetrics.leading());
    }

    if (fParagraphStyle.getStrutStyle().getStrutEnabled()) {
        fStrutMetrics.updateLineMetrics(fEmptyMetrics);
    }
}
#else
void ParagraphImpl::computeEmptyMetrics() {

    // The empty metrics is used to define the height of the empty lines
    // Unfortunately, Flutter has 2 different cases for that:
    // 1. An empty line inside the text
    // 2. An empty paragraph
    // In the first case SkParagraph takes the metrics from the default paragraph style
    // In the second case it should take it from the current text style
    bool emptyParagraph = fRuns.empty();
    TextStyle textStyle = paragraphStyle().getTextStyle();
    if (emptyParagraph && !fTextStyles.empty()) {
        textStyle = fTextStyles.back().fStyle;
    }

    auto typefaces = fontCollection()->findTypefaces(
        textStyle.getFontFamilies(), textStyle.getFontStyle(), textStyle.getFontArguments());
    auto typeface = typefaces.empty() ? nullptr : typefaces.front();

    SkFont font(typeface, textStyle.getFontSize());
    fEmptyMetrics = InternalLineMetrics(font, paragraphStyle().getStrutStyle().getForceStrutHeight());

    if (!paragraphStyle().getStrutStyle().getForceStrutHeight() &&
        textStyle.getHeightOverride()) {
        const auto intrinsicHeight = fEmptyMetrics.height();
        const auto strutHeight = textStyle.getHeight() * textStyle.getFontSize();
        if (paragraphStyle().getStrutStyle().getHalfLeading()) {
            fEmptyMetrics.update(
                fEmptyMetrics.ascent(),
                fEmptyMetrics.descent(),
                fEmptyMetrics.leading() + strutHeight - intrinsicHeight);
        } else {
            const auto multiplier = strutHeight / intrinsicHeight;
            fEmptyMetrics.update(
                fEmptyMetrics.ascent() * multiplier,
                fEmptyMetrics.descent() * multiplier,
                fEmptyMetrics.leading() * multiplier);
        }
    }

    if (emptyParagraph) {
        // For an empty text we apply both TextHeightBehaviour flags
        // In case of non-empty paragraph TextHeightBehaviour flags will be applied at the appropriate place
        // We have to do it here because we skip wrapping for an empty text
        auto disableFirstAscent =
            (paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableFirstAscent) ==
            TextHeightBehavior::kDisableFirstAscent;
        auto disableLastDescent =
            (paragraphStyle().getTextHeightBehavior() & TextHeightBehavior::kDisableLastDescent) ==
            TextHeightBehavior::kDisableLastDescent;
        fEmptyMetrics.update(
            disableFirstAscent ? fEmptyMetrics.rawAscent() : fEmptyMetrics.ascent(),
            disableLastDescent ? fEmptyMetrics.rawDescent() : fEmptyMetrics.descent(),
            fEmptyMetrics.leading());
    }

    if (fParagraphStyle.getStrutStyle().getStrutEnabled()) {
        fStrutMetrics.updateLineMetrics(fEmptyMetrics);
    }
}
#endif

SkString ParagraphImpl::getEllipsis() const {

    auto ellipsis8 = fParagraphStyle.getEllipsis();
    auto ellipsis16 = fParagraphStyle.getEllipsisUtf16();
    if (!ellipsis8.isEmpty()) {
        return ellipsis8;
    } else {
        return SkUnicode::convertUtf16ToUtf8(fParagraphStyle.getEllipsisUtf16());
    }
}

#ifdef ENABLE_TEXT_ENHANCE
WordBreakType ParagraphImpl::getWordBreakType() const {
    return fParagraphStyle.getStrutStyle().getWordBreakType();
}

LineBreakStrategy ParagraphImpl::getLineBreakStrategy() const {
    return fParagraphStyle.getStrutStyle().getLineBreakStrategy();
}
#endif

void ParagraphImpl::updateFontSize(size_t from, size_t to, SkScalar fontSize) {
#ifdef ENABLE_TEXT_ENHANCE
  crashdump::ParagraphScope crashScope(this, "updateFontSize");
#endif
  SkASSERT(from == 0 && to == fText.size());
  auto defaultStyle = fParagraphStyle.getTextStyle();
  defaultStyle.setFontSize(fontSize);
  fParagraphStyle.setTextStyle(defaultStyle);

  for (auto& textStyle : fTextStyles) {
    textStyle.fStyle.setFontSize(fontSize);
  }

  fState = std::min(fState, kIndexed);
  fOldWidth = 0;
  fOldHeight = 0;
}

void ParagraphImpl::updateTextAlign(TextAlign textAlign) {
    fParagraphStyle.setTextAlign(textAlign);

    if (fState >= kLineBroken) {
        fState = kLineBroken;
    }
}

void ParagraphImpl::updateForegroundPaint(size_t from, size_t to, SkPaint paint) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "updateForegroundPaint");
#endif
    SkASSERT(from == 0 && to == fText.size());
    auto defaultStyle = fParagraphStyle.getTextStyle();
    defaultStyle.setForegroundColor(paint);
    fParagraphStyle.setTextStyle(defaultStyle);

    for (auto& textStyle : fTextStyles) {
        textStyle.fStyle.setForegroundColor(paint);
    }
}

void ParagraphImpl::updateBackgroundPaint(size_t from, size_t to, SkPaint paint) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "updateBackgroundPaint");
#endif
    SkASSERT(from == 0 && to == fText.size());
    auto defaultStyle = fParagraphStyle.getTextStyle();
    defaultStyle.setBackgroundColor(paint);
    fParagraphStyle.setTextStyle(defaultStyle);

    for (auto& textStyle : fTextStyles) {
        textStyle.fStyle.setBackgroundColor(paint);
    }
}

#ifdef ENABLE_TEXT_ENHANCE
ParagraphPainter::PaintID ParagraphImpl::updateTextStyleColorAndForeground(TextStyle& textStyle, SkColor color)
{
    textStyle.setColor(color);
    if (textStyle.hasForeground()) {
        auto paintOrID = textStyle.getForegroundPaintOrID();
        SkPaint* paint = std::get_if<SkPaint>(&paintOrID);
        if (paint) {
            paint->setColor(color);
            textStyle.setForegroundPaint(*paint);
        } else {
            auto paintID = std::get_if<ParagraphPainter::PaintID>(&paintOrID);
            if (paintID) {
                return *paintID;
            }
        }
    }
    return INVALID_PAINT_ID;
}

std::vector<ParagraphPainter::PaintID> ParagraphImpl::updateColor(size_t from, size_t to, SkColor color,
    UtfEncodeType encodeType) {
    std::vector<ParagraphPainter::PaintID> unresolvedPaintID;
    crashdump::ParagraphScope crashScope(this, "updateColor");
    if (from >= to) {
        return unresolvedPaintID;
    }
    this->ensureUTF16Mapping();
    if (encodeType == UtfEncodeType::kUtf8) {
        from = (from < SkToSizeT(fUTF8IndexForUTF16Index.size())) ? fUTF8IndexForUTF16Index[from] : fText.size();
        to = (to < SkToSizeT(fUTF8IndexForUTF16Index.size())) ? fUTF8IndexForUTF16Index[to] : fText.size();
    }
    if (from == 0 && to == fText.size()) {
        auto defaultStyle = fParagraphStyle.getTextStyle();
        auto paintID = updateTextStyleColorAndForeground(defaultStyle, color);
        if (paintID != INVALID_PAINT_ID) {
            unresolvedPaintID.emplace_back(paintID);
        }
        fParagraphStyle.setTextStyle(defaultStyle);
    }

    for (auto& textStyle : fTextStyles) {
        auto& fRange = textStyle.fRange;
        if (to < fRange.end) {
            break;
        }
        if (from > fRange.start) {
            continue;
        }
        auto paintID = updateTextStyleColorAndForeground(textStyle.fStyle, color);
        if (paintID != INVALID_PAINT_ID) {
            unresolvedPaintID.emplace_back(paintID);
        }
    }
    for (auto& line : fLines) {
        line.setTextBlobCachePopulated(false);
    }
    return unresolvedPaintID;
}

bool ParagraphImpl::isAutoSpaceEnabled() const
{
    return paragraphStyle().getEnableAutoSpace() || TextParameter::GetAutoSpacingEnable();
}

SkScalar ParagraphImpl::clusterUsingAutoSpaceWidth(const Cluster& cluster) const
{
    if(!isAutoSpaceEnabled() || cluster.runIndex() == EMPTY_RUN){
        return cluster.width();
    }
    Run& run = cluster.run();
    size_t start = cluster.startPos();
    size_t end = cluster.endPos();
    float correction = 0.0f;
    if (end > start && !run.getAutoSpacings().empty()) {
        correction = run.getAutoSpacings()[end - 1].fX - run.getAutoSpacings()[start].fY;
    }

    return cluster.width() + std::max(0.0f, correction);
}

bool ParagraphImpl::preCalculateSingleRunAutoSpaceWidth(SkScalar floorWidth)
{
    SkScalar singleRunWidth = fRuns[0].fAdvance.fX;
    if (!isAutoSpaceEnabled()) {
        return singleRunWidth <= floorWidth - this->detectIndents(0) - this->detectTailIndents(0);
    }
    SkScalar totalFakeSpacing = 0.0f;
    ClusterIndex endOfClusters = fClusters.size();
    for (size_t cluster = 1; cluster < endOfClusters; ++cluster) {
        totalFakeSpacing += (fClusters[cluster].needAutoSpacing())
            ? fClusters[cluster - 1].getFontSize() / AUTO_SPACING_WIDTH_RATIO : 0;
    }
    singleRunWidth += totalFakeSpacing;
    return singleRunWidth <= floorWidth - this->detectIndents(0) - this->detectTailIndents(0);
}

std::vector<TextBlobRecordInfo> ParagraphImpl::getTextBlobRecordInfo()
{
    std::vector<TextBlobRecordInfo> textBlobRecordInfos;
    for (auto& line : fLines) {
        for (auto& block : line.fTextBlobCache) {
            TextBlobRecordInfo recordInfo;
            recordInfo.fBlob = block.fBlob;
            recordInfo.fOffset = block.fOffset;
            recordInfo.fPaint = block.fPaint;
            textBlobRecordInfos.emplace_back(recordInfo);
        }
    }
    return textBlobRecordInfos;
}

bool ParagraphImpl::canPaintAllText() const
{
    for (auto& line : fLines) {
        if (line.ellipsis() != nullptr) {
            return false;
        }
    }
    return !fExceededMaxLines;
}
#endif
TArray<TextIndex> ParagraphImpl::countSurroundingGraphemes(TextRange textRange) const {
    textRange = textRange.intersection({0, fText.size()});
    TArray<TextIndex> graphemes;
    if (textRange.start >= textRange.end || textRange.start >= fCodeUnitProperties.size()) {
        TEXT_LOGW("Invalid text range[%{public}zu %{public}zu] code size %{public}d", textRange.start, textRange.end,
            fCodeUnitProperties.size());
        return graphemes;
    }
    if ((fCodeUnitProperties[textRange.start] & SkUnicode::CodeUnitFlags::kGraphemeStart) == 0) {
        // Count the previous partial grapheme
        graphemes.emplace_back(textRange.start);
    }
    for (auto index = textRange.start; index < textRange.end; ++index) {
        if ((fCodeUnitProperties[index] & SkUnicode::CodeUnitFlags::kGraphemeStart) != 0) {
            graphemes.emplace_back(index);
        }
    }
    return graphemes;
}

TextIndex ParagraphImpl::findPreviousGraphemeBoundary(TextIndex utf8) const {
    while (utf8 > 0 &&
          (fCodeUnitProperties[utf8] & SkUnicode::CodeUnitFlags::kGraphemeStart) == 0) {
        --utf8;
    }
    return utf8;
}

TextIndex ParagraphImpl::findNextGraphemeBoundary(TextIndex utf8) const {
    while (utf8 < fText.size() &&
          (fCodeUnitProperties[utf8] & SkUnicode::CodeUnitFlags::kGraphemeStart) == 0) {
        ++utf8;
    }
    return utf8;
}

TextIndex ParagraphImpl::findNextGlyphClusterBoundary(TextIndex utf8) const {
    while (utf8 < fText.size() &&
          (fCodeUnitProperties[utf8] & SkUnicode::CodeUnitFlags::kGlyphClusterStart) == 0) {
        ++utf8;
    }
    return utf8;
}

TextIndex ParagraphImpl::findPreviousGlyphClusterBoundary(TextIndex utf8) const {
    while (utf8 > 0 &&
          (fCodeUnitProperties[utf8] & SkUnicode::CodeUnitFlags::kGlyphClusterStart) == 0) {
        --utf8;
    }
    return utf8;
}

void ParagraphImpl::ensureUTF16Mapping() {
    fillUTF16MappingOnce([&] {
        SkUnicode::extractUtfConversionMapping(
                this->text(),
                [&](size_t index) { fUTF8IndexForUTF16Index.emplace_back(index); },
                [&](size_t index) { fUTF16IndexForUTF8Index.emplace_back(index); });
    });
}

void ParagraphImpl::visit(const Visitor& visitor) {
#ifdef ENABLE_TEXT_ENHANCE
    crashdump::ParagraphScope crashScope(this, "visit");
#endif
#ifndef ENABLE_TEXT_ENHANCE
    int lineNumber = 0;
    for (auto& line : fLines) {
        line.ensureTextBlobCachePopulated();
        for (auto& rec : line.fTextBlobCache) {
            if (rec.fBlob == nullptr) {
                continue;
            }
            SkTextBlob::Iter iter(*rec.fBlob);
            SkTextBlob::Iter::ExperimentalRun run;

            STArray<128, uint32_t> clusterStorage;
            const Run* R = rec.fVisitor_Run;
            const uint32_t* clusterPtr = &R->fClusterIndexes[0];

            if (R->fClusterStart > 0) {
                int count = R->fClusterIndexes.size();
                clusterStorage.reset(count);
                for (int i = 0; i < count; ++i) {
                    clusterStorage[i] = R->fClusterStart + R->fClusterIndexes[i];
                }
                clusterPtr = &clusterStorage[0];
            }
            clusterPtr += rec.fVisitor_Pos;

            while (iter.experimentalNext(&run)) {
                const Paragraph::VisitorInfo info = {
                    run.font,
                    rec.fOffset,
                    rec.fClipRect.fRight,
                    run.count,
                    run.glyphs,
                    run.positions,
                    clusterPtr,
                    0,  // flags
                };
                visitor(lineNumber, &info);
                clusterPtr += run.count;
            }
        }
        visitor(lineNumber, nullptr);   // signal end of line
        lineNumber += 1;
    }
#endif
}

#ifdef ENABLE_TEXT_ENHANCE
int ParagraphImpl::getLineNumberAt(TextIndex codeUnitIndex) const {
    for (size_t i = 0; i < fLines.size(); ++i) {
        auto& line = fLines[i];
        if (line.text().contains({codeUnitIndex, codeUnitIndex + 1})) {
            return i;
        }
    }
    return -1;
}
#else
int ParagraphImpl::getLineNumberAt(TextIndex codeUnitIndex) const {
    if (codeUnitIndex >= fText.size()) {
        return -1;
    }
    size_t startLine = 0;
    size_t endLine = fLines.size() - 1;
    if (fLines.empty() || fLines[endLine].textWithNewlines().end <= codeUnitIndex) {
        return -1;
    }

    while (endLine > startLine) {
        // startLine + 1 <= endLine, so we have startLine <= midLine <= endLine - 1.
        const size_t midLine = (endLine + startLine) / 2;
        const TextRange midLineRange = fLines[midLine].textWithNewlines();
        if (codeUnitIndex < midLineRange.start) {
            endLine = midLine - 1;
        } else if (midLineRange.end <= codeUnitIndex) {
            startLine = midLine + 1;
        } else {
            return midLine;
        }
    }
    SkASSERT(startLine == endLine);
    return startLine;
}
#endif

int ParagraphImpl::getLineNumberAtUTF16Offset(size_t codeUnitIndex) {
    this->ensureUTF16Mapping();
    if (codeUnitIndex >= SkToSizeT(fUTF8IndexForUTF16Index.size())) {
        return -1;
    }
    const TextIndex utf8 = fUTF8IndexForUTF16Index[codeUnitIndex];
    return getLineNumberAt(utf8);
}

bool ParagraphImpl::getLineMetricsAt(int lineNumber, LineMetrics* lineMetrics) const {
    if (lineNumber < 0 || lineNumber >= fLines.size()) {
        return false;
    }
    auto& line = fLines[lineNumber];
    if (lineMetrics) {
        *lineMetrics = line.getMetrics();
    }
    return true;
}

#ifdef ENABLE_TEXT_ENHANCE
TextRange ParagraphImpl::getLineUtf16TextRange(int lineNumber, bool includeSpaces) {
    ensureUTF16Mapping();
    TextRange lineRange = getActualTextRange(lineNumber, includeSpaces);
    return {getUTF16IndexWithOverflowCheck(lineRange.start), getUTF16IndexWithOverflowCheck(lineRange.end)};
}
#endif

TextRange ParagraphImpl::getActualTextRange(int lineNumber, bool includeSpaces) const {
    if (lineNumber < 0 || lineNumber >= fLines.size()) {
#ifdef ENABLE_TEXT_ENHANCE
        return {0, 0};
#else
        return EMPTY_TEXT;
#endif
    }
    auto& line = fLines[lineNumber];
    return includeSpaces ? line.text() : line.trimmedText();
}

#ifdef ENABLE_TEXT_ENHANCE
bool ParagraphImpl::getGlyphClusterAt(TextIndex codeUnitIndex, GlyphClusterInfo* glyphInfo) {
    for (size_t i = 0; i < fLines.size(); ++i) {
        auto& line = fLines[i];
        if (!line.text().contains({codeUnitIndex, codeUnitIndex})) {
            continue;
        }
        for (auto c = line.clustersWithSpaces().start; c < line.clustersWithSpaces().end; ++c) {
            auto& cluster = fClusters[c];
            if (cluster.contains(codeUnitIndex)) {
                std::vector<TextBox> boxes;
                line.getRectsForRange(cluster.textRange(),
                                      RectHeightStyle::kTight,
                                      RectWidthStyle::kTight,
                                      boxes);
                if (boxes.size() > 0) {
                    if (glyphInfo) {
                        *glyphInfo = {boxes[0].rect, cluster.textRange(), boxes[0].direction};
                    }
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}
#else
bool ParagraphImpl::getGlyphClusterAt(TextIndex codeUnitIndex, GlyphClusterInfo* glyphInfo) {
    const int lineNumber = getLineNumberAt(codeUnitIndex);
    if (lineNumber == -1) {
        return false;
    }
    auto& line = fLines[lineNumber];
    for (auto c = line.clustersWithSpaces().start; c < line.clustersWithSpaces().end; ++c) {
        auto& cluster = fClusters[c];
        if (cluster.contains(codeUnitIndex)) {
            std::vector<TextBox> boxes;
            line.getRectsForRange(cluster.textRange(),
                                    RectHeightStyle::kTight,
                                    RectWidthStyle::kTight,
                                    boxes);
            if (!boxes.empty()) {
                if (glyphInfo) {
                    *glyphInfo = {boxes[0].rect, cluster.textRange(), boxes[0].direction};
                }
                return true;
            }
        }
    }
    return false;
}
#endif

#ifdef ENABLE_TEXT_ENHANCE
bool ParagraphImpl::getClosestGlyphClusterAt(SkScalar dx,
                                             SkScalar dy,
                                             GlyphClusterInfo* glyphInfo) {
    auto res = this->getGlyphPositionAtCoordinate(dx, dy);
    auto textIndex = res.position + (res.affinity == Affinity::kDownstream ? 0 : 1);
    GlyphClusterInfo gci;
    if (this->getGlyphClusterAt(textIndex, glyphInfo ? glyphInfo : &gci)) {
        return true;
    } else {
        return false;
    }
}
#else
bool ParagraphImpl::getClosestGlyphClusterAt(SkScalar dx,
                                             SkScalar dy,
                                             GlyphClusterInfo* glyphInfo) {
    const PositionWithAffinity res = this->getGlyphPositionAtCoordinate(dx, dy);
    SkASSERT(res.position != 0 || res.affinity != Affinity::kUpstream);
    const size_t utf16Offset = res.position + (res.affinity == Affinity::kDownstream ? 0 : -1);
    this->ensureUTF16Mapping();
    SkASSERT(utf16Offset < SkToSizeT(fUTF8IndexForUTF16Index.size()));
    return this->getGlyphClusterAt(fUTF8IndexForUTF16Index[utf16Offset], glyphInfo);
}
#endif

bool ParagraphImpl::getGlyphInfoAtUTF16Offset(size_t codeUnitIndex, GlyphInfo* glyphInfo) {
    this->ensureUTF16Mapping();
    if (codeUnitIndex >= SkToSizeT(fUTF8IndexForUTF16Index.size())) {
        return false;
    }
    const TextIndex utf8 = fUTF8IndexForUTF16Index[codeUnitIndex];
    const int lineNumber = getLineNumberAt(utf8);
    if (lineNumber == -1) {
        return false;
    }
    if (glyphInfo == nullptr) {
        return true;
    }
    const TextLine& line = fLines[lineNumber];
    const TextIndex startIndex = findPreviousGraphemeBoundary(utf8);
    const TextIndex endIndex = findNextGraphemeBoundary(utf8 + 1);
    const ClusterIndex glyphClusterIndex = clusterIndex(utf8);
    const Cluster& glyphCluster = cluster(glyphClusterIndex);

    // `startIndex` and `endIndex` must be on the same line.
    std::vector<TextBox> boxes;
    line.getRectsForRange({startIndex, endIndex}, RectHeightStyle::kTight, RectWidthStyle::kTight, boxes);
    // TODO: currently placeholders with height=0 and width=0 are ignored so boxes
    // can be empty. These placeholders should still be reported for their
    // offset information.
    if (glyphInfo && !boxes.empty()) {
        *glyphInfo = {
            boxes[0].rect,
            { fUTF16IndexForUTF8Index[startIndex], fUTF16IndexForUTF8Index[endIndex] },
            boxes[0].direction,
            glyphCluster.run().isEllipsis(),
        };
    }
    return true;
}

bool ParagraphImpl::getClosestUTF16GlyphInfoAt(SkScalar dx, SkScalar dy, GlyphInfo* glyphInfo) {
    const PositionWithAffinity res = this->getGlyphPositionAtCoordinate(dx, dy);
    SkASSERT(res.position != 0 || res.affinity != Affinity::kUpstream);
    const size_t utf16Offset = res.position + (res.affinity == Affinity::kDownstream ? 0 : -1);
    return getGlyphInfoAtUTF16Offset(utf16Offset, glyphInfo);
}

#ifdef ENABLE_TEXT_ENHANCE
RSFont ParagraphImpl::getFontAt(TextIndex codeUnitIndex) const
{
    for (auto& run : fRuns) {
        const auto textRange = run.textRange();
        if (textRange.start <= codeUnitIndex && codeUnitIndex < textRange.end) {
            return run.font();
        }
    }
    return RSFont();
}
#else
SkFont ParagraphImpl::getFontAt(TextIndex codeUnitIndex) const {
    for (auto& run : fRuns) {
        const auto textRange = run.textRange();
        if (textRange.start <= codeUnitIndex && codeUnitIndex < textRange.end) {
            return run.font();
        }
    }
    return SkFont();
}
#endif

#ifndef ENABLE_TEXT_ENHANCE
SkFont ParagraphImpl::getFontAtUTF16Offset(size_t codeUnitIndex) {
    ensureUTF16Mapping();
    if (codeUnitIndex >= SkToSizeT(fUTF8IndexForUTF16Index.size())) {
        return SkFont();
    }
    const TextIndex utf8 = fUTF8IndexForUTF16Index[codeUnitIndex];
    for (auto& run : fRuns) {
        const auto textRange = run.textRange();
        if (textRange.start <= utf8 && utf8 < textRange.end) {
            return run.font();
        }
    }
    return SkFont();
}
#endif

std::vector<Paragraph::FontInfo> ParagraphImpl::getFonts() const {
    std::vector<FontInfo> results;
    for (auto& run : fRuns) {
        results.emplace_back(run.font(), run.textRange());
    }
    return results;
}

#ifdef ENABLE_TEXT_ENHANCE
RSFontMetrics ParagraphImpl::measureText()
{
    crashdump::ParagraphScope crashScope(this, "measureText");
    RSFontMetrics metrics;
    if (fRuns.empty()) {
        return metrics;
    }

    auto& firstFont = const_cast<RSFont&>(fRuns.front().font());
    RSRect firstBounds;
    auto firstStr = text(fRuns.front().textRange());
    firstFont.GetMetrics(&metrics);
    auto decompressFont = firstFont;
    scaleFontWithCompressionConfig(decompressFont, ScaleOP::DECOMPRESS);
    metricsIncludeFontPadding(&metrics, decompressFont);
    firstFont.MeasureText(firstStr.data(), firstStr.size(), RSDrawing::TextEncoding::UTF8, &firstBounds);
    fGlyphsBoundsTop = firstBounds.GetTop();
    fGlyphsBoundsBottom = firstBounds.GetBottom();
    fGlyphsBoundsLeft = firstBounds.GetLeft();
    float realWidth = 0;
    for (size_t i = 0; i < fRuns.size(); ++i) {
        auto run = fRuns[i];
        auto& font = const_cast<RSFont&>(run.font());
        RSRect bounds;
        auto str = text(run.textRange());
        auto advance = font.MeasureText(str.data(), str.size(), RSDrawing::TextEncoding::UTF8, &bounds);
        realWidth += advance;
        if (i == 0) {
            realWidth -= ((advance - (bounds.GetRight() - bounds.GetLeft())) / 2);
        }
        if (i == (fRuns.size() - 1)) {
            realWidth -= ((advance - (bounds.GetRight() - bounds.GetLeft())) / 2);
        }
        fGlyphsBoundsTop = std::min(fGlyphsBoundsTop, bounds.GetTop());
        fGlyphsBoundsBottom = std::max(fGlyphsBoundsBottom, bounds.GetBottom());
    }
    fGlyphsBoundsRight = realWidth + fGlyphsBoundsLeft;
    return metrics;
}

std::vector<std::shared_ptr<TextLineBase>> ParagraphImpl::GetTextLines() {
    crashdump::ParagraphScope crashScope(this, "GetTextLines");
    std::vector<std::shared_ptr<TextLineBase>> textLineBases;
    textLineBases.reserve(fLines.size());
    for (int i = 0; i < fLines.size(); ++i) {
        // Hand out the shared_ptr that owns each line: zero copy (refcount bump) and the
        // returned TextLine stays alive independently of the paragraph (true shared ownership).
        textLineBases.emplace_back(std::make_shared<TextLineBaseImpl>(fLines.sharedAt(i)));
    }

    return textLineBases;
}

size_t ParagraphImpl::prefixByteCountUntilChar(size_t index) {
    convertUtf8ToUnicode(fText);
    if (fUnicodeIndexForUTF8Index.empty()) {
        return std::numeric_limits<size_t>::max();
    }
    auto it = std::lower_bound(fUnicodeIndexForUTF8Index.begin(), fUnicodeIndexForUTF8Index.end(), index);
    if (it != fUnicodeIndexForUTF8Index.end() && *it == index) {
        return std::distance(fUnicodeIndexForUTF8Index.begin(), it);
    } else {
        return std::numeric_limits<size_t>::max();
    }
}

void ParagraphImpl::copyProperties(const ParagraphImpl& source) {
    fText = source.fText;
#ifdef ENABLE_TEXT_ENHANCE
    fHasTabCharacter = source.fHasTabCharacter;
#endif
    fTextStyles = source.fTextStyles;
    fPlaceholders = source.fPlaceholders;
    fParagraphStyle = source.fParagraphStyle;
    fFontCollection = source.fFontCollection;
    fUnicode = source.fUnicode;

    fState = kUnknown;
    fUnresolvedGlyphs = 0;
    fPicture = nullptr;
    fStrutMetrics = false;
    fOldWidth = 0;
    fOldHeight = 0;
    fHasLineBreaks = false;
    fHasWhitespacesInside = false;
    fTrailingSpaces = 0;
}

std::unique_ptr<Paragraph> ParagraphImpl::createCroppedCopy(size_t startIndex, size_t count) {
    crashdump::ParagraphScope crashScope(this, "createCroppedCopy");
    std::unique_ptr<ParagraphImpl> paragraph = std::make_unique<ParagraphImpl>();
    paragraph->copyProperties(*this);

    // change range
    auto validStart = prefixByteCountUntilChar(startIndex);
    if (validStart == std::numeric_limits<size_t>::max()) {
        return nullptr;
    }
    // For example, when the clipped string str1 is "123456789"
    // startIndex=2, count=std:: numeric_imits<size_t>:: max(), the resulting string str2 is "3456789".
    // When startIndex=3 and count=3, crop the generated string str3 to "456"
    TextRange firstDeleteRange(0, validStart);
    paragraph->fText.remove(0, validStart);
    paragraph->resetTextStyleRange(firstDeleteRange);
    paragraph->resetPlaceholderRange(firstDeleteRange);

    if (count != std::numeric_limits<size_t>::max()) {
        auto invalidStart = paragraph->prefixByteCountUntilChar(count);
        if (invalidStart == std::numeric_limits<size_t>::max()) {
            return nullptr;
        }
        auto invalidEnd = paragraph->fText.size();
        TextRange secodeDeleteRange(invalidStart, invalidEnd);
        paragraph->fText.remove(invalidStart, invalidEnd - invalidStart);
        paragraph->resetTextStyleRange(secodeDeleteRange);
        paragraph->resetPlaceholderRange(secodeDeleteRange);
    }
    return paragraph;
}

void ParagraphImpl::initUnicodeText() {
    this->fUnicodeText = convertUtf8ToUnicode(fText);
}

void ParagraphImpl::detectTabCharacter()
{
    fHasTabCharacter = false;
    for (size_t i = 0; i < fText.size(); ++i) {
        if (fText[i] == '\t') {
            fHasTabCharacter = true;
            return;
        }
    }
}

// Currently, only support to generate text and text shadow paint regions.
// Can't accurately calculate the paint region of italic fonts(including fake italic).
SkIRect ParagraphImpl::generatePaintRegion(SkScalar x, SkScalar y) {
    if (fState < kFormatted) {
        TEXT_LOGW("Call generatePaintRegion when paragraph is not formatted");
        return SkIRect::MakeXYWH(x, y, 0, 0);
    }

    if (fPaintRegion.has_value()) {
        return fPaintRegion.value().makeOffset(x, y).roundOut();
    }

    fPaintRegion = SkRect::MakeEmpty();
    for (auto& line : fLines) {
        SkRect linePaintRegion = line.generatePaintRegion(0, 0);
        fPaintRegion->join(linePaintRegion);
    }
    return fPaintRegion.value().makeOffset(x, y).roundOut();
}

std::unique_ptr<Paragraph> ParagraphImpl::CloneSelf()
{
    crashdump::ParagraphScope crashScope(this, "CloneSelf");
    std::unique_ptr<ParagraphImpl> paragraph = std::make_unique<ParagraphImpl>();

    paragraph->fFontCollection = this->fFontCollection;
    paragraph->fParagraphStyle = this->fParagraphStyle;
    paragraph->fAlphabeticBaseline = this->fAlphabeticBaseline;
    paragraph->fIdeographicBaseline = this->fIdeographicBaseline;
    paragraph->fGlyphsBoundsTop = this->fGlyphsBoundsTop;
    paragraph->fGlyphsBoundsBottom = this->fGlyphsBoundsBottom;
    paragraph->fGlyphsBoundsLeft = this->fGlyphsBoundsLeft;
    paragraph->fGlyphsBoundsRight = this->fGlyphsBoundsRight;
    paragraph->fHeight = this->fHeight;
    paragraph->fWidth = this->fWidth;
    paragraph->fMaxIntrinsicWidth = this->fMaxIntrinsicWidth;
    paragraph->fMinIntrinsicWidth = this->fMinIntrinsicWidth;
    paragraph->fLongestLine = this->fLongestLine;
    paragraph->fLongestLineWithIndent = this->fLongestLineWithIndent;
    paragraph->fExceededMaxLines = this->fExceededMaxLines;

    paragraph->fLetterSpaceStyles = this->fLetterSpaceStyles;
    paragraph->fWordSpaceStyles = this->fWordSpaceStyles;
    paragraph->fBackgroundStyles = this->fBackgroundStyles;
    paragraph->fForegroundStyles = this->fForegroundStyles;
    paragraph->fShadowStyles = this->fShadowStyles;
    paragraph->fDecorationStyles = this->fDecorationStyles;
    paragraph->fTextStyles = this->fTextStyles;
    paragraph->fPlaceholders = this->fPlaceholders;
    paragraph->fText = this->fText;
#ifdef ENABLE_TEXT_ENHANCE
    paragraph->fHasTabCharacter = this->fHasTabCharacter;
    paragraph->fHasBorderClusters = this->fHasBorderClusters;
#endif

    paragraph->fState = this->fState;
    paragraph->fRuns = this->fRuns;
    paragraph->fClusters = this->fClusters;
    paragraph->fCodeUnitProperties = this->fCodeUnitProperties;
    paragraph->fClustersIndexFromCodeUnit = this->fClustersIndexFromCodeUnit;

    paragraph->fWords = this->fWords;
    paragraph->fFirstLineIndent = this->fFirstLineIndent;
    paragraph->fTailIndents = this->fTailIndents;
    paragraph->fHeadIndents = this->fHeadIndents;
    paragraph->fParagraphStartLines = this->fParagraphStartLines;
    paragraph->fBidiRegions = this->fBidiRegions;

    paragraph->fUTF8IndexForUTF16Index = this->fUTF8IndexForUTF16Index;
    paragraph->fUTF16IndexForUTF8Index = this->fUTF16IndexForUTF8Index;
    paragraph->fUnresolvedGlyphs = this->fUnresolvedGlyphs;
    paragraph->fUnresolvedCodepoints = this->fUnresolvedCodepoints;

    for (auto& line : this->fLines) {
        paragraph->fLines.emplace_back(line.CloneSelf());
    }

    paragraph->fPicture = this->fPicture;
    paragraph->fFontSwitches = this->fFontSwitches;
    paragraph->fEmptyMetrics = this->fEmptyMetrics;
    paragraph->fStrutMetrics = this->fStrutMetrics;

    paragraph->fOldWidth = this->fOldWidth;
    paragraph->fOldHeight = this->fOldHeight;
    paragraph->fMaxWidthWithTrailingSpaces = this->fMaxWidthWithTrailingSpaces;

    paragraph->fUnicode = this->fUnicode;
    paragraph->fHasLineBreaks = this->fHasLineBreaks;
    paragraph->fHasWhitespacesInside = this->fHasWhitespacesInside;
    paragraph->fTrailingSpaces = this->fTrailingSpaces;
    paragraph->fLineNumber = this->fLineNumber;
    paragraph->fEllipsisRange = this->fEllipsisRange;

    for (auto& run : paragraph->fRuns) {
        run.setOwner(paragraph.get());
    }
    for (auto& cluster : paragraph->fClusters) {
        cluster.setOwner(paragraph.get());
    }
    for (auto& line : paragraph->fLines) {
        line.setParagraphImpl(paragraph.get());
    }
    return paragraph;
}

#endif

#ifndef ENABLE_TEXT_ENHANCE
void ParagraphImpl::extendedVisit(const ExtendedVisitor& visitor) {
    int lineNumber = 0;
    for (auto& line : fLines) {
        line.iterateThroughVisualRuns(
            false,
            [&](const Run* run,
                SkScalar runOffsetInLine,
                TextRange textRange,
                SkScalar* runWidthInLine) {
                *runWidthInLine = line.iterateThroughSingleRunByStyles(
                TextLine::TextAdjustment::GlyphCluster,
                run,
                runOffsetInLine,
                textRange,
                StyleType::kNone,
                [&](TextRange textRange,
                    const TextStyle& style,
                    const TextLine::ClipContext& context) {
                    SkScalar correctedBaseline = SkScalarFloorToScalar(
                        line.baseline() + style.getBaselineShift() + 0.5);
                    SkPoint offset =
                        SkPoint::Make(line.offset().fX + context.fTextShift,
                                      line.offset().fY + correctedBaseline);
                    SkRect rect = context.clip.makeOffset(line.offset());
                    AutoSTArray<16, SkRect> glyphBounds;
                    glyphBounds.reset(SkToInt(run->size()));
                    run->font().getBounds(run->glyphs().data(),
                                          SkToInt(run->size()),
                                          glyphBounds.data(),
                                          nullptr);
                    STArray<128, uint32_t> clusterStorage;
                    const uint32_t* clusterPtr = run->clusterIndexes().data();
                    if (run->fClusterStart > 0) {
                        clusterStorage.reset(context.size);
                        for (size_t i = 0; i < context.size; ++i) {
                          clusterStorage[i] =
                              run->fClusterStart + run->fClusterIndexes[i];
                        }
                        clusterPtr = &clusterStorage[0];
                    }
                    const Paragraph::ExtendedVisitorInfo info = {
                        run->font(),
                        offset,
                        SkSize::Make(rect.width(), rect.height()),
                        SkToS16(context.size),
                        &run->glyphs()[context.pos],
                        &run->fPositions[context.pos],
                        &glyphBounds[context.pos],
                        clusterPtr,
                        0,  // flags
                    };
                    visitor(lineNumber, &info);
                });
            return true;
            });
        visitor(lineNumber, nullptr);   // signal end of line
        lineNumber += 1;
    }
}

int ParagraphImpl::getPath(int lineNumber, SkPath* dest) {
    int notConverted = 0;
    auto& line = fLines[lineNumber];
    line.iterateThroughVisualRuns(
              false,
              [&](const Run* run,
                  SkScalar runOffsetInLine,
                  TextRange textRange,
                  SkScalar* runWidthInLine) {
          *runWidthInLine = line.iterateThroughSingleRunByStyles(
          TextLine::TextAdjustment::GlyphCluster,
          run,
          runOffsetInLine,
          textRange,
          StyleType::kNone,
          [&](TextRange textRange,
              const TextStyle& style,
              const TextLine::ClipContext& context) {
              const SkFont& font = run->font();
              SkScalar correctedBaseline = SkScalarFloorToScalar(
                line.baseline() + style.getBaselineShift() + 0.5);
              SkPoint offset =
                  SkPoint::Make(line.offset().fX + context.fTextShift,
                                line.offset().fY + correctedBaseline);
              SkRect rect = context.clip.makeOffset(offset);
              struct Rec {
                  SkPath* fPath;
                  SkPoint fOffset;
                  const SkPoint* fPos;
                  int fNotConverted;
              } rec =
                  {dest, SkPoint::Make(rect.left(), rect.top()),
                   &run->positions()[context.pos], 0};
              font.getPaths(&run->glyphs()[context.pos], context.size,
                    [](const SkPath* path, const SkMatrix& mx, void* ctx) {
                        Rec* rec = reinterpret_cast<Rec*>(ctx);
                        if (path) {
                            SkMatrix total = mx;
                            total.postTranslate(rec->fPos->fX + rec->fOffset.fX,
                                                rec->fPos->fY + rec->fOffset.fY);
                            rec->fPath->addPath(*path, total);
                        } else {
                            rec->fNotConverted++;
                        }
                        rec->fPos += 1; // move to the next glyph's position
                    }, &rec);
              notConverted += rec.fNotConverted;
          });
        return true;
    });

    return notConverted;
}
#endif

SkPath Paragraph::GetPath(SkTextBlob* textBlob) {
    SkPath path;
    SkTextBlobRunIterator iter(textBlob);
    while (!iter.done()) {
        SkFont font = iter.font();
        struct Rec { SkPath* fDst; SkPoint fOffset; const SkPoint* fPos; } rec =
            {&path, {textBlob->bounds().left(), textBlob->bounds().top()},
             iter.points()};
        font.getPaths(iter.glyphs(), iter.glyphCount(),
            [](const SkPath* src, const SkMatrix& mx, void* ctx) {
                Rec* rec = (Rec*)ctx;
                if (src) {
                    SkMatrix tmp(mx);
                    tmp.postTranslate(rec->fPos->fX - rec->fOffset.fX,
                                      rec->fPos->fY - rec->fOffset.fY);
                    rec->fDst->addPath(*src, tmp);
                }
                rec->fPos += 1;
            },
            &rec);
        iter.next();
    }
    return path;
}

bool ParagraphImpl::containsEmoji(SkTextBlob* textBlob) {
    bool result = false;
    SkTextBlobRunIterator iter(textBlob);
    while (!iter.done() && !result) {
        // Walk through all the text by codepoints
        this->getUnicode()->forEachCodepoint(iter.text(), iter.textSize(),
           [&](SkUnichar unichar, int32_t start, int32_t end, int32_t count) {
                if (this->getUnicode()->isEmoji(unichar)) {
                    result = true;
                }
            });
        iter.next();
    }
    return result;
}

bool ParagraphImpl::containsColorFontOrBitmap(SkTextBlob* textBlob) {
    SkTextBlobRunIterator iter(textBlob);
    bool flag = false;
    while (!iter.done() && !flag) {
        iter.font().getPaths(
            (const SkGlyphID*) iter.glyphs(),
            iter.glyphCount(),
            [](const SkPath* path, const SkMatrix& mx, void* ctx) {
                if (path == nullptr) {
                    bool* flag1 = (bool*)ctx;
                    *flag1 = true;
                }
            }, &flag);
        iter.next();
    }
    return flag;
}

#ifdef ENABLE_TEXT_ENHANCE
size_t ParagraphImpl::findNextUTF8Position(size_t utf8Pos) const
{
    // Use binary search to find the first UTF-8 position greater than utf8Pos.
    auto it = std::upper_bound(fUTF8IndexForUTF16Index.begin(),
                               fUTF8IndexForUTF16Index.end(),
                               utf8Pos);
    return (it != fUTF8IndexForUTF16Index.end()) ? *it : fText.size();
}

PositionWithAffinity ParagraphImpl::getCharacterPositionAtCoordinate(SkScalar dx, SkScalar dy,
    RSDrawing::TextEncoding encoding) {
    crashdump::ParagraphScope crashScope(this, "getCharacterPositionAtCoordinate");
    if (fText.isEmpty()) {
        return {0, Affinity::kDownstream};
    }
    this->ensureUTF16Mapping();
    for (auto& line : fLines) {
        auto offsetY = line.offset().fY;
        if ((dy >= (offsetY + line.height())) && (&line != &fLines.back())) {
            continue;
        }
        auto result = line.getCharacterPositionAtCoordinate(dx, encoding);
        return result;
    }
    return {0, Affinity::kDownstream};
}

// Template helper: find glyph range for char-to-glyph conversion
template <typename Iterator>
ParagraphImpl::CharToGlyphResult ParagraphImpl::findGlyphRangeForCharToGlyph(Iterator begin, Iterator end,
    TextRange charRange, size_t clusterStart, size_t currentGlyphIndex) const
{
    size_t globalFirstGlyph = currentGlyphIndex;
    size_t globalLastGlyph = currentGlyphIndex;
    size_t adjustedCharStart = charRange.start;
    size_t adjustedCharEnd = charRange.end;

    auto it_start = std::upper_bound(begin, end, charRange.start - clusterStart);
    if (it_start != begin) {
        --it_start;
    }
    if (it_start != end) {
        globalFirstGlyph = currentGlyphIndex + static_cast<size_t>(it_start - begin);
        adjustedCharStart = *it_start + clusterStart;
    }

    auto it_end = std::lower_bound(it_start, end, charRange.end - clusterStart);
    if (it_end != end) {
        globalLastGlyph = currentGlyphIndex + static_cast<size_t>(it_end - begin);
        adjustedCharEnd = *it_end + clusterStart;
    }

    CharToGlyphResult result;
    result.glyphRange = GlyphRange(globalFirstGlyph, globalLastGlyph);
    result.adjustedCharStart = adjustedCharStart;
    result.adjustedCharEnd = adjustedCharEnd;
    return result;
}

// Template helper: find glyph range for glyph-to-char conversion
template <typename Iterator>
GlyphRange ParagraphImpl::findGlyphRangeForGlyphToChar(Iterator begin, Iterator end,
    TextRange charRange, size_t clusterStart, size_t currentGlyphIndex) const
{
    size_t adjustedGlyphStart = currentGlyphIndex;
    size_t adjustedGlyphEnd = currentGlyphIndex;

    auto it_start = std::lower_bound(begin, end, charRange.start - clusterStart);
    if (it_start != end) {
        adjustedGlyphStart = currentGlyphIndex + static_cast<size_t>(it_start - begin);
    }

    auto it_end = std::lower_bound(it_start, end, charRange.end - clusterStart);
    if (it_end != end) {
        adjustedGlyphEnd = currentGlyphIndex + static_cast<size_t>(it_end - begin);
    }
    return GlyphRange(adjustedGlyphStart, adjustedGlyphEnd);
}

// Unified glyph-to-char range processing (handles both LTR and RTL)
void ParagraphImpl::processGlyphToCharRange(const Run& run, GlyphRange localGlyphRange,
    size_t currentGlyphIndex, ProcessingContext& context)
{
    const uint32_t* clusterIndexes = run.fGlyphData->clusterIndexes.data();
    const size_t clusterSize = run.fGlyphData->clusterIndexes.size();
    const size_t clusterStart = run.fClusterStart;

    // Calculate char range from glyph positions
    size_t firstChar = clusterStart + clusterIndexes[localGlyphRange.start];
    size_t lastChar = clusterStart + clusterIndexes[localGlyphRange.end];

    // In RTL, cluster indexes are reversed
    if (!run.leftToRight()) {
        firstChar = clusterStart + clusterIndexes[clusterSize - 1 - localGlyphRange.start];
        lastChar = clusterStart + clusterIndexes[clusterSize - 1 - localGlyphRange.end];
    }

    // Adjust to grapheme boundaries
    size_t adjustedFirstChar = this->findPreviousGraphemeBoundary(firstChar);
    size_t adjustedLastChar = this->findNextGraphemeBoundary(lastChar);
    context.targetRange.updateRange(adjustedFirstChar, adjustedLastChar);

    // Find corresponding glyph range
    TextRange adjustedCharRange(adjustedFirstChar, adjustedLastChar);
    GlyphRange glyphRange;
    if (run.leftToRight()) {
        glyphRange = findGlyphRangeForGlyphToChar(clusterIndexes, clusterIndexes + clusterSize,
            adjustedCharRange, clusterStart, currentGlyphIndex);
    } else {
        glyphRange = findGlyphRangeForGlyphToChar(std::make_reverse_iterator(clusterIndexes + clusterSize),
            std::make_reverse_iterator(clusterIndexes), adjustedCharRange, clusterStart, currentGlyphIndex);
    }
    context.actualRange.updateRange(glyphRange.start, glyphRange.end);
}


// Unified char-to-glyph range processing (handles both LTR and RTL)
void ParagraphImpl::processCharToGlyphRange(const Run& run, size_t overlapStart,
    size_t overlapEnd, size_t currentGlyphIndex, ProcessingContext& context)
{
    const uint32_t* clusterIndexes = run.fGlyphData->clusterIndexes.data();
    const size_t clusterSize = run.fGlyphData->clusterIndexes.size();
    const size_t clusterStart = run.fClusterStart;

    // Adjust to grapheme boundaries
    size_t adjustedStart = this->findPreviousGraphemeBoundary(overlapStart);
    size_t adjustedEnd = this->findNextGraphemeBoundary(overlapEnd);

    // Find corresponding glyph range and cluster-based character range
    TextRange adjustedCharRange(adjustedStart, adjustedEnd);
    CharToGlyphResult result;
    if (run.leftToRight()) {
        result = findGlyphRangeForCharToGlyph(clusterIndexes, clusterIndexes + clusterSize,
            adjustedCharRange, clusterStart, currentGlyphIndex);
    } else {
        result = findGlyphRangeForCharToGlyph(std::make_reverse_iterator(clusterIndexes + clusterSize),
            std::make_reverse_iterator(clusterIndexes), adjustedCharRange, clusterStart, currentGlyphIndex);
    }

    context.targetRange.updateRange(result.glyphRange.start, result.glyphRange.end);
    context.actualRange.updateRange(result.adjustedCharStart, result.adjustedCharEnd);
}

TextRange ParagraphImpl::getCharacterRangeForGlyphRange(size_t glyphStart, size_t glyphEnd,
    GlyphRange* actualGlyphRange, RSDrawing::TextEncoding encoding) {
    crashdump::ParagraphScope crashScope(this, "getCharacterRangeForGlyphRange");
    if (fText.isEmpty() || fRuns.empty()) {
        if (actualGlyphRange != nullptr) {
            *actualGlyphRange = EMPTY_RANGE;
        }
        return EMPTY_RANGE;
    }

    ProcessingContext context;
    size_t currentGlyphIndex = 0;
    // Iterate through each run to find overlapping glyphs
    for (const auto& run : fRuns) {
        // Calculate the overlap between the requested glyph range and this run's glyph range
        const size_t overlapStart = std::max(currentGlyphIndex, glyphStart);
        const size_t overlapEnd = std::min(currentGlyphIndex + run.size(), glyphEnd);
        if (overlapStart < overlapEnd) {
            const size_t localGlyphStart = overlapStart - currentGlyphIndex;
            const size_t localGlyphEnd = overlapEnd - currentGlyphIndex;
            const size_t clusterSize = run.fGlyphData->clusterIndexes.size();
            if (localGlyphEnd < clusterSize && localGlyphStart < clusterSize) {
                processGlyphToCharRange(run, GlyphRange(localGlyphStart, localGlyphEnd), currentGlyphIndex, context);
            }
        }
        currentGlyphIndex += run.size();
        if (currentGlyphIndex >= glyphEnd) {
            break;
        }
    }
    if (context.targetRange.start == SIZE_MAX) {
        if (actualGlyphRange != nullptr) {
            *actualGlyphRange = EMPTY_RANGE;
        }
        return EMPTY_RANGE;
    }
    if (actualGlyphRange != nullptr) {
        *actualGlyphRange = GlyphRange(context.actualRange.start, context.actualRange.end);
    }
    if (encoding == RSDrawing::TextEncoding::UTF16) {
        this->ensureUTF16Mapping();
        return TextRange(
            this->getUTF16IndexWithOverflowCheck(context.targetRange.start),
            this->getUTF16IndexWithOverflowCheck(context.targetRange.end)
        );
    }
    return TextRange(context.targetRange.start, context.targetRange.end);
}

GlyphRange ParagraphImpl::getGlyphRangeForCharacterRange(size_t charStart, size_t charEnd,
    TextRange* actualCharRange, RSDrawing::TextEncoding encoding) {
    crashdump::ParagraphScope crashScope(this, "getGlyphRangeForCharacterRange");
    if (fText.isEmpty() || fRuns.empty()) {
        if (actualCharRange != nullptr) {
            *actualCharRange = EMPTY_RANGE;
        }
        return EMPTY_RANGE;
    }

    if (encoding == RSDrawing::TextEncoding::UTF16) {
        this->ensureUTF16Mapping();
        charStart = this->getUTF8Index(charStart);
        charEnd = this->getUTF8Index(charEnd);

        // If conversion resulted in collapsed range (e.g., surrogate pair),
        // extend charEnd to the next UTF-8 position
        if (charStart == charEnd) {
            charEnd = this->findNextUTF8Position(charEnd);
        }
    }

    ProcessingContext context;
    size_t currentGlyphIndex = 0;
    // Iterate through each run to find overlapping characters
    for (const auto& run : fRuns) {
        const TextRange runTextRange = run.textRange();
        const size_t overlapStart = std::max(runTextRange.start, charStart);
        const size_t overlapEnd = std::min(runTextRange.end, charEnd);
        if (overlapStart < overlapEnd) {
            processCharToGlyphRange(run, overlapStart, overlapEnd, currentGlyphIndex, context);
        }
        currentGlyphIndex += run.size();
        if (runTextRange.start >= charEnd) {
            break;
        }
    }

    if (context.targetRange.start == SIZE_MAX) {
        if (actualCharRange != nullptr) {
            *actualCharRange = EMPTY_RANGE;
        }
        return EMPTY_RANGE;
    }
    if (actualCharRange != nullptr) {
        if (encoding == RSDrawing::TextEncoding::UTF16) {
            *actualCharRange = TextRange(
                this->getUTF16IndexWithOverflowCheck(context.actualRange.start),
                this->getUTF16IndexWithOverflowCheck(context.actualRange.end)
            );
        } else {
            *actualCharRange = TextRange(context.actualRange.start, context.actualRange.end);
        }
    }
    return GlyphRange(context.targetRange.start, context.targetRange.end);
}

std::string_view ParagraphImpl::GetState() const
{
    static std::unordered_map<InternalState, std::string_view> state = {
        {kUnknown, "Unknow"},
        {kIndexed, "Indexed"},
        {kShaped, "Shaped"},
        {kLineBroken, "LineBroken"},
        {kFormatted, "Formatted"},
        {kDrawn, "Drawn"},
    };
    return state[fState];
}

std::string ParagraphImpl::GetDumpInfo() const
{
    std::ostringstream paragraphInfo;
    paragraphInfo << "Paragraph dump:Text sz:" << fText.size() << ",State:" << GetState()
                  << ",TextDraw:" << (fSkipTextBlobDrawing ? "T" : "F") << ",";
    uint32_t glyphSize = 0;
    uint32_t runIndex = 0;
    for (auto& run : fRuns) {
        // family/id come from the typeface; glyph IDs below are the shaping result
        // copied verbatim into the drawn SkTextBlob (Run::copyTo), matching the RS.
        auto typeface = run.font().GetTypeface();
        paragraphInfo << "Run" << runIndex << " glyph sz:" << run.size() << ",rng["
                      << run.textRange().start << "-" << run.textRange().end << "),family:"
                      << (typeface ? typeface->GetFamilyName() : "null") << ",id:"
                      << (typeface ? typeface->GetUniqueID() : 0) << ",";
        paragraphInfo << "glyphs:[";
        for (SkGlyphID g : run.glyphs()) {
            paragraphInfo << g << " ";
        }
        paragraphInfo << "],";
        glyphSize += run.size();
        runIndex++;
    }
    uint32_t blockIndex = 0;
    for (auto& block : fTextStyles) {
        const auto& style = block.fStyle;
        paragraphInfo << "Blk" << blockIndex << " rng[" << block.fRange.start << "-"
                      << block.fRange.end << "),sz:" << style.getFontSize() << ",clr:" << std::hex
                      << style.getColor() << std::dec << ",ht:" << style.getHeight() << ",wt:"
                      << style.getFontStyle().GetWeight() << ",wd:" << style.getFontStyle().GetWidth()
                      << ",slt:" << style.getFontStyle().GetSlant() << ",";
        blockIndex++;
    }
    paragraphInfo << "Paragraph glyph sz:" << glyphSize << ",";
    uint32_t lineIndex = 0;
    for (auto& line : fLines) {
        auto runs = line.getLineAllRuns();
        if (lineIndex > 0) {
            paragraphInfo << ",";
        }
        if (!runs.empty()) {
            paragraphInfo << "L" << lineIndex << " run rng:" << runs.front() << "-" << runs.back();
        }
        lineIndex++;
    }
    return paragraphInfo.str();
}

bool TypefaceHasWghtAxis(const RSFont& font)
{
    auto typeface = font.GetTypeface();
    if (typeface == nullptr) {
        return false;
    }
    int axisCount = typeface->GetVariationDesignPosition(nullptr, 0);
    if (axisCount <= 0) {
        return false;
    }
    std::vector<RSFontArguments::VariationPosition::Coordinate> coords(axisCount);
    typeface->GetVariationDesignPosition(coords.data(), axisCount);
    SkFourByteTag wghtTag = SkSetFourByteTag('w', 'g', 'h', 't');
    return std::any_of(coords.begin(), coords.end(), [wghtTag](const auto& coord) {
        return coord.axis == wghtTag;
    });
}

/**
 * Add path information for a specific run and glyph range.
 * @param run The run to add path information for.
 * @param range The cluster range of glyphs to include.
 * @param offset The offset of the run within the paragraph.
 * @param textStyle The text style associated with the run.
 * @param pathInfo The vector to store the path information.
 */
bool addPathInfo(const Run* run, const ClusterRange& range, const SkPoint& offset, const TextStyle& textStyle,
    std::vector<PathInfo>& pathInfo)
{
    bool allSuccess = true;
    const SkSpan<const SkGlyphID>& glyphs = run->glyphs();
    const SkSpan<const SkPoint>& offsets = run->offsets();
    const SkSpan<const SkPoint>& positions = run->positions();
    const RSFont& font = run->font();
    RSFont pathFont = font;
    pathFont.SetEmbolden(TypefaceHasWghtAxis(font) ? false : font.IsEmbolden());
    for (size_t i = 0; i < glyphs.size(); i++) {
        size_t glyphIndex = EMPTY_INDEX;
        glyphIndex = run->leftToRight() ? (run->clusterRange().start + i) : (run->clusterRange().end - 1 - i);
        if (glyphIndex < range.start || glyphIndex >= range.end) {
            continue;
        }

        RSPath path;
        if (pathFont.GetPathForGlyph(glyphs[i], &path)) {
            pathInfo.push_back({path, textStyle.getColor(), {offset.fX + offsets[i].fX + positions[i].fX, offset.fY}});
        } else {
            TEXT_LOGE("Failed to get path for glyph [%{public}d]", glyphs[i]);
            allSuccess = false;
        }
    }
    return allSuccess;
}

bool ParagraphImpl::addPathInfoFromLine(
    const TextLine& line, const ClusterRange& range, std::vector<PathInfo>& pathInfo)
{
    bool allSuccess = true;
    line.iterateThroughVisualRuns(TextLine::EllipsisReadStrategy::READ_REPLACED_WORD, false,
        [this, &line, &range, &pathInfo, &allSuccess](
            const Run* run, SkScalar runOffsetInLine, TextRange textRange, SkScalar* width){
            if (run->placeholderStyle() != nullptr) {
                *width = run->advance().fX;
                return true;
            }
            *width = line.iterateThroughSingleRunByStyles(TextLine::TextAdjustment::GlyphCluster, run,
                runOffsetInLine, textRange, StyleType::kForeground,
                [this, &line, &range, run, &pathInfo, &allSuccess](
                TextRange textRange, const TextStyle& style, const TextLine::ClipContext& context) {
                    // Defensive: EMPTY_INDEX is not a valid text index.
                    // It must never reach clusterIndex(), whose lookup is
                    // bounds-checked and traps (SIGILL) on out-of-range input.
                    if (textRange.start == EMPTY_INDEX || textRange.end == EMPTY_INDEX) {
                        TEXT_LOGE("Abnormal textRange");
                        return;
                    }
                    ClusterRange boxClusterRange = {clusterIndex(textRange.start), clusterIndex(textRange.end)};
                    const auto& mixClusterRange = intersection(range, boxClusterRange);
                    if (mixClusterRange == EMPTY_RANGE) {
                        return;
                    }
                    SkScalar correctedBaseline =
                        SkScalarFloorToScalar(line.baseline() + style.getTotalVerticalShift() + 0.5);
                    if (getParagraphStyle().getVerticalAlignment() != TextVerticalAlign::BASELINE) {
                        correctedBaseline =
                            SkScalarFloorToScalar(line.baseline() + context.run->getRunTotalShift() + 0.5);
                    }
                    SkPoint fOffset = SkPoint::Make(line.offset().fX + context.fTextShift,
                        line.offset().fY + correctedBaseline -
                        (context.run ? context.run->fCompressionBaselineShift : 0));
                    if (!addPathInfo(run, mixClusterRange, fOffset, style, pathInfo)) {
                        allSuccess = false;
                    }
            });
            return true;
        });
    return allSuccess;
}

std::pair<std::vector<PathInfo>, bool> ParagraphImpl::getTextPathByClusterRange(SkRange<size_t> range)
{
    std::vector<PathInfo> pathInfo;
    if (range.start > range.end) {
        return {pathInfo, false};
    }
    if (range.end > SkToSizeT(fClusters.size())) {
        range.end = SkToSizeT(fClusters.size());
    }
    bool allSuccess = true;
    for (int i = 0; i < fLines.size(); i++) {
        if (!addPathInfoFromLine(fLines[i], range, pathInfo)) {
            allSuccess = false;
        }
    }
    return {pathInfo, allSuccess};
}

#ifdef ENABLE_TEXT_ENHANCE
// Whitelist for the shaping fast path: only the classes below can skip harfbuzz.
// Emoji is checked first because a few emoji-presentation codepoints (3030, 303D,
// 3297, 3299) live inside the CJK ranges of the simplified chinese class.
// Everything that needs real shaping is left out on purpose: combining marks,
// ZWJ/variation-selector/keycap sequences, skin tone modifiers (1F3FB-1F3FF),
// regional indicators (1F1E6-1F1FF, flag ligatures), and all complex scripts.

// Sorted emoji-presentation ranges (BMP + SMP), equivalent to the emoji
// whitelist that used to be a long if/else chain. Binary search avoids walking
// every condition for non-emoji (and thus non-whitelisted) codepoints.
static const SkRange<SkUnichar> kEmojiRanges[] = {
    // BMP
    {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3},
    {0x25AA, 0x25AB}, {0x25B6, 0x25B6}, {0x25C0, 0x25C0}, {0x25FB, 0x25FE},
    {0x2600, 0x2604}, {0x260E, 0x260E}, {0x2611, 0x2611}, {0x2614, 0x2615},
    {0x2618, 0x2618}, {0x261D, 0x261D}, {0x2620, 0x2620}, {0x2622, 0x2623},
    {0x2626, 0x2626}, {0x262A, 0x262A}, {0x262E, 0x262F}, {0x2638, 0x263A},
    {0x2640, 0x2640}, {0x2642, 0x2642}, {0x2648, 0x2653}, {0x265F, 0x2660},
    {0x2663, 0x2663}, {0x2665, 0x2666}, {0x2668, 0x2668}, {0x267B, 0x267B},
    {0x267E, 0x267F}, {0x2692, 0x2697}, {0x2699, 0x2699}, {0x269B, 0x269C},
    {0x26A0, 0x26A1}, {0x26A7, 0x26A7}, {0x26AA, 0x26AB}, {0x26B0, 0x26B1},
    {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26C8, 0x26C8}, {0x26CE, 0x26CF},
    {0x26D1, 0x26D1}, {0x26D3, 0x26D4}, {0x26E9, 0x26EA}, {0x26F0, 0x26F5},
    {0x26F7, 0x26FA}, {0x26FD, 0x26FD}, {0x2702, 0x2702}, {0x2705, 0x2705},
    {0x2708, 0x270D}, {0x270F, 0x270F}, {0x2712, 0x2712}, {0x2714, 0x2714},
    {0x2716, 0x2716}, {0x271D, 0x271D}, {0x2721, 0x2721}, {0x2728, 0x2728},
    {0x2733, 0x2734}, {0x2744, 0x2744}, {0x2747, 0x2747}, {0x274C, 0x274C},
    {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2763, 0x2764},
    {0x2795, 0x2797}, {0x27A1, 0x27A1}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
    {0x2934, 0x2935}, {0x2B05, 0x2B07}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50},
    {0x2B55, 0x2B55}, {0x3030, 0x3030}, {0x303D, 0x303D}, {0x3297, 0x3297},
    {0x3299, 0x3299},
    // SMP
    {0x1F000, 0x1F0FF}, {0x1F200, 0x1F2FF}, {0x1F300, 0x1F3FA},
    {0x1F400, 0x1F6FF}, {0x1F900, 0x1F9FF}, {0x1FA70, 0x1FAFF},
};

static bool isEmojiCodepoint(SkUnichar unicode) {
    auto it = std::lower_bound(
        std::begin(kEmojiRanges), std::end(kEmojiRanges), unicode,
        [](const SkRange<SkUnichar>& range, SkUnichar value) {
            return range.end < value;
        });
    return it != std::end(kEmojiRanges) && unicode >= it->start;
}

// Opening CJK brackets (〈《「『【〔〖〘〚（［｛｟) excluded from the fast path.
// HarmonyOS Sans SC maps them to half-width glyphs through the raw cmap lookup,
// while the full-width forms produced by the standard harfbuzz path come from
// the GSUB 'calt' feature, which the fast path does not apply.
constexpr SkUnichar kFastPathExcludedBrackets[] = {
    0x3008, 0x300A, 0x300C, 0x300E, 0x3010, 0x3014, 0x3016, 0x3018, 0x301A,
    0xFF08, 0xFF3B, 0xFF5B, 0xFF5F,
};

static bool isFastPathExcludedBracket(SkUnichar unicode) {
    return std::binary_search(std::begin(kFastPathExcludedBrackets),
                              std::end(kFastPathExcludedBrackets), unicode);
}

// Classifies the ASCII range (< 0x80): hard line breaks, other control
// characters, the halfwidth space and ASCII digits. Any remaining ASCII
// (Latin letters, halfwidth punctuation) is not in the whitelist.
static FastPathCharClass classifyAsciiFastPathChar(SkUnichar unicode) {
    // Hard line breaks (\n, \r) have no glyph of their own. They are transparent
    // to segmentation (see collectFastPathSegments) and attach to the adjacent
    // run, matching harfbuzz's control-codepoint handling.
    if (unicode == 0x0A || unicode == 0x0D) {
        return FastPathCharClass::kLineBreak;
    }

    if (unicode < 0x20) {
        return FastPathCharClass::kUnsupported;
    }

    // Halfwidth space, common in Chinese text.
    if (unicode == 0x20) {
        return FastPathCharClass::kSimplifiedChinese;
    }

    // ASCII digits
    if (unicode >= 0x30 && unicode <= 0x39) {
        return FastPathCharClass::kASCIIDigits;
    }

    return FastPathCharClass::kUnsupported;
}

// Simplified chinese ranges: CJK Extension A, compat ideographs, CJK
// punctuation/symbols and fullwidth forms. Latin/Greek/Cyrillic/general
// punctuation/currency/math are excluded on purpose: they require shaping
// (kerning/ligatures) that the fast path does not apply, which would
// diverge from the harfbuzz result.
static const SkRange<SkUnichar> kSimplifiedChineseRanges[] = {
    {0x3000, 0x3029},  // CJK punctuation (excl. 302A-302F tone marks)
    {0x3030, 0x303F},  // CJK symbols (3030/303D are emoji, caught earlier)
    {0x3400, 0x4DBF},  // CJK Extension A
    {0x4E00, 0x9FFF},  // CJK Unified Ideographs (hot path in classifyFastPathChar)
    {0xF900, 0xFAFF},  // CJK Compat Ideographs
    {0xFF00, 0xFF60},  // Fullwidth Forms
};

// True when unicode falls into one of kSimplifiedChineseRanges. Emoji and
// excluded brackets inside those ranges (3030/303D and the opening brackets)
// are checked before this in classifyFastPathChar and take precedence.
static bool isSimplifiedChineseCodepoint(SkUnichar unicode) {
    auto it = std::lower_bound(
        std::begin(kSimplifiedChineseRanges), std::end(kSimplifiedChineseRanges), unicode,
        [](const SkRange<SkUnichar>& range, SkUnichar value) {
            return range.end < value;
        });
    return it != std::end(kSimplifiedChineseRanges) && unicode >= it->start;
}

FastPathCharClass ParagraphImpl::classifyFastPathChar(SkUnichar unicode) {
    // Hot path: CJK Unified Ideographs — the overwhelming majority of Chinese
    // text. A single range check avoids walking the emoji whitelist first
    // (all emoji codepoints live outside this range).
    if (unicode >= 0x4E00 && unicode <= 0x9FFF) {
        return FastPathCharClass::kSimplifiedChinese;
    }

    // Any remaining ASCII (control characters, line breaks, space, digits,
    // Latin letters, halfwidth punctuation) is classified without the emoji
    // table so regular-path text does not pay the emoji lookup cost.
    if (unicode < 0x80) {
        return classifyAsciiFastPathChar(unicode);
    }

    // Emoji-presentation codepoints (BMP + SMP), resolved via a sorted range
    // table with binary search instead of a long if/else chain.
    if (isEmojiCodepoint(unicode)) {
        return FastPathCharClass::kEmoji;
    }

    // Opening brackets must keep the full-width advance of the standard path,
    // so they fall back to harfbuzz (see kFastPathExcludedBrackets above).
    if (isFastPathExcludedBracket(unicode)) {
        return FastPathCharClass::kUnsupported;
    }

    // Simplified chinese remainder, resolved like the emoji ranges above via
    // a sorted range table with binary search.
    if (isSimplifiedChineseCodepoint(unicode)) {
        return FastPathCharClass::kSimplifiedChinese;
    }

    return FastPathCharClass::kUnsupported;
}

// True when the style requests a font family other than the HarmonyOS Sans
// series or the collection defaults; such text is tagged as custom so that
// the user-specified family shapes it with the highest priority
static bool requestsCustomFont(const std::vector<SkString>& fontFamilies,
                               const std::vector<SkString>& defaultFamilies) {
    if (fontFamilies.empty() || fontFamilies == defaultFamilies) {
        return false;
    }
    for (const auto& family : fontFamilies) {
        if (!family.equals("HarmonyOS Sans SC") && !family.equals("Sans-serif")) {
            return true;
        }
    }
    return false;
}

// Checks a block's text style for fast path eligibility (the style-level gates
// that are independent of the character content).
static bool isBlockStyleEligible(const TextStyle& style, const SkString& paragraphLocale) {
    // Priority typefaces (custom symbols, HMSymbol etc.) are shaped by the
    // full harfbuzz path; the fast path cannot honor them.
    if (!style.getFontTypefaces().empty()) {
        return false;
    }
    if (style.isCustomSymbol()) {
        return false;
    }
    // Only simplified-chinese locales are safe for the fast path.
    // Traditional chinese (Hant/TW/HK/MO) selects different glyph variants
    // and other languages (ja/ko/en) may shape differently. Falls back to the
    // paragraph-level locale, matching harfbuzz's LangIterator.
    SkString locale = style.getLocale();
    if (locale.isEmpty()) {
        locale = paragraphLocale;
    }
    if (!locale.isEmpty()) {
        bool isSimplifiedZh = locale.startsWith("zh") &&
            !locale.contains("Hant") && !locale.contains("TW") &&
            !locale.contains("HK") && !locale.contains("MO");
        if (!isSimplifiedZh) {
            return false;
        }
    }
    if (!style.getFontFeatures().empty()) {
        return false;
    }
    if (style.getLetterSpacing() != 0) {
        return false;
    }
    if (style.getWordSpacing() != 0) {
        return false;
    }
    return true;
}

// Segmentation state accumulated while scanning one block for fast path
// segments: the segment currently being built, plus the leading line-break run
// that has no preceding segment to attach to and must join the next one.
struct FastPathScanState {
    size_t fSegmentStart = 0;
    FastPathCharClass fSegmentClass = FastPathCharClass::kUnsupported;
    bool fHasPendingLineBreak = false;
    size_t fPendingLineBreakStart = 0;
};

// Remembers where a leading line-break run starts so that it can join the
// following run (harfbuzz keeps control characters in the current font run).
static void recordFastPathLineBreak(size_t lineBreakOffset, FastPathScanState& state) {
    if (state.fSegmentClass == FastPathCharClass::kUnsupported && !state.fHasPendingLineBreak) {
        state.fHasPendingLineBreak = true;
        state.fPendingLineBreakStart = lineBreakOffset;
    }
}

// Opens the current segment on its first classified character (folding in the
// pending leading line-break run, if any) or closes the previous segment when
// the character class changes.
static void advanceFastPathSegment(const Block& block, size_t charTextOffset,
                                   FastPathCharClass charClass,
                                   std::vector<FastPathSegment>& segments,
                                   FastPathScanState& state) {
    const size_t charTextStart = block.fRange.start + charTextOffset;
    if (state.fSegmentClass == FastPathCharClass::kUnsupported) {
        state.fSegmentClass = charClass;
        state.fSegmentStart = state.fHasPendingLineBreak
            ? block.fRange.start + state.fPendingLineBreakStart
            : charTextStart;
        state.fHasPendingLineBreak = false;
    } else if (charClass != state.fSegmentClass) {
        segments.emplace_back(FastPathSegment{
            TextRange(state.fSegmentStart, charTextStart), state.fSegmentClass, &block});
        state.fSegmentClass = charClass;
        state.fSegmentStart = charTextStart;
    }
}

// Emits the segment accumulated for the scanned block, merging it with the
// previous segment when both would be shaped by the same run.
static void finishFastPathBlockSegments(const Block& block, FastPathScanState& state,
                                        std::vector<FastPathSegment>& segments) {
    if (state.fSegmentClass == FastPathCharClass::kUnsupported && state.fHasPendingLineBreak) {
        // The block consists only of line breaks: shape them with the block's
        // own font, as harfbuzz would.
        state.fSegmentClass = FastPathCharClass::kCustom;
        state.fSegmentStart = block.fRange.start + state.fPendingLineBreakStart;
    }
    if (state.fSegmentClass == FastPathCharClass::kUnsupported) {
        return;
    }
    TextRange segmentRange(state.fSegmentStart, block.fRange.end);
    // Mirror OneLineShaper::iterateThroughFontStyles: adjacent blocks whose
    // shaping attributes match are shaped as a single run, so extend the
    // previous segment instead of emitting a separate one.
    if (!segments.empty()) {
        FastPathSegment& prev = segments.back();
        if (prev.fClass == state.fSegmentClass && prev.fRange.end == segmentRange.start &&
            prev.fBlock->fStyle.matchOneAttribute(StyleType::kFont, block.fStyle)) {
            prev.fRange.end = segmentRange.end;
            return;
        }
    }
    segments.emplace_back(FastPathSegment{segmentRange, state.fSegmentClass, &block});
}

// Scans one block for fast path eligibility and appends its segments. Returns
// false as soon as the block or any of its characters is not eligible.
bool ParagraphImpl::collectFastPathSegmentsInBlock(const Block& block,
                                                   const SkString& paragraphLocale,
                                                   std::vector<FastPathSegment>& segments) {
    const TextStyle& style = block.fStyle;
    if (!isBlockStyleEligible(style, paragraphLocale)) {
        return false;
    }
    // The custom font tag has the highest priority: it replaces the script
    // tags of every non-emoji character of the block
    bool useCustomFont = requestsCustomFont(
        style.getFontFamilies(), fFontCollection->getDefaultFamilyNames());

    auto text = this->text(block.fRange);
    const char* ptr = text.begin();
    const char* end = text.end();
    FastPathScanState state;
    state.fSegmentStart = block.fRange.start;

    while (ptr < end) {
        const char* charStart = ptr;
        SkUnichar unicode = SkUTF::NextUTF8(&ptr, end);
        FastPathCharClass charClass = classifyFastPathChar(unicode);
        const size_t charTextOffset = static_cast<size_t>(charStart - text.begin());

        // Hard line breaks are transparent to segmentation: they carry no
        // glyph of their own and, like harfbuzz's control-codepoint handling,
        // never start a new run. They stay in the current run, or - at the
        // start of the text - join the next one.
        if (charClass == FastPathCharClass::kLineBreak) {
            recordFastPathLineBreak(charTextOffset, state);
            continue;
        }
        if (charClass == FastPathCharClass::kUnsupported) {
            return false;
        }
        if (useCustomFont && charClass != FastPathCharClass::kEmoji) {
            charClass = FastPathCharClass::kCustom;
        }
        advanceFastPathSegment(block, charTextOffset, charClass, segments, state);
    }

    finishFastPathBlockSegments(block, state, segments);
    return true;
}

// Checks every block for fast path eligibility and splits the text into segments
// of consecutive characters with the same tag. Each segment is shaped into one
// run by OneLineShaper::shapeFastPath. Returns false (with no usable output) as
// soon as any block or character is not eligible for the fast path.
bool ParagraphImpl::collectFastPathSegments(SkSpan<Block> blocks,
                                            std::vector<FastPathSegment>& segments) {
    const SkString paragraphLocale = this->paragraphStyle().getTextStyle().getLocale();
    segments.reserve(segments.size() + blocks.size());
    for (const Block& block : blocks) {
        if (!collectFastPathSegmentsInBlock(block, paragraphLocale, segments)) {
            return false;
        }
    }
    return true;
}
#endif
#endif

}  // namespace textlayout
}  // namespace skia
