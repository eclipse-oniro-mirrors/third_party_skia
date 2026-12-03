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
// ParagraphCrashDump.h (see that header for the rationale). ParagraphImpl
// keeps only the accessor prechecks (run()/cluster()/block()) that call
// ReportFatalBounds() right before the trapping access; everything on the
// fatal path lives here. Core skia is not involved: the trap still comes
// from the original fRuns[i]/fClusters[i]/fTextStyles[i] access after the
// dump returns.

#ifdef ENABLE_TEXT_ENHANCE

#include "modules/skparagraph/src/ParagraphCrashDump.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <stdarg.h>

#include <securec.h>                          // vsnprintf_s / snprintf_s
#include "log.h"                             // LOGE
#include "modules/skparagraph/src/ParagraphImpl.h"

namespace skia {
namespace textlayout {

// ============================================================================
// OHOS: crash-time paragraph state dump (see ParagraphCrashDump.h).
//
// sk_collection_check_bounds (SkAssert.h) traps the process on any
// SkTArray/SkSpan index OOB without printing anything in release builds.
// The accessor prechecks in ParagraphImpl (run()/cluster()/block()) call
// ReportFatalBounds() right before the trapping access, so hilog around the
// crash carries enough data to reproduce the failure: text digest, every
// layout-affecting property of the paragraph style (incl. strut and default
// text style) and of each block's text style, run/cluster/block/line tables
// (runs carry the font matching result: family name + glyph IDs), counts
// and the state-machine phase.
//
// Constraints for this code (fatal path, process about to die):
//  - re-entrancy suppressed (a precheck hit while a dump is in flight must
//    not start a second dump);
//  - only fixed stack buffers and the securec formatters are used (no
//    ostringstream / std::string of our own, nothing that depends on
//    further allocation; the per-run family name lookup is the one
//    deliberate exception — best effort, the trap ends the process anyway);
//  - reads of paragraph data are best effort: if the data itself is corrupt
//    the dump may die too, which is acceptable (faultlogger still captures
//    the original SIGILL stack).
// ============================================================================
namespace crashdump {

namespace {

// Re-entrancy guard: the dump itself walks the paragraph's collections, so a
// precheck hit while a dump is already in flight must not produce a second
// dump. Intentionally never reset: the caller traps right after the dump, and
// any bounds failure raised by the dump itself must not report again.
std::atomic<bool>& Dumping() {
    static std::atomic<bool> dumping{false};
    return dumping;
}

constexpr size_t kTextDigestBytes = 4096;   // digest window (whole short texts)
constexpr int kMaxDumpedRuns = 16;          // run table cap
constexpr size_t kMaxDumpedGlyphIds = 16;   // glyph id list cap per run
constexpr int kMaxDumpedBlocks = 16;        // block table cap
constexpr int kMaxDumpedLines = 8;          // line table cap
constexpr int kMaxDumpedTailClusters = 4;   // last clusters (runIndex source)
constexpr size_t kLineSize = 512;           // one dump line, hilog-safe
constexpr size_t kFamiliesBytes = 168;       // family list buffer (%.164s + "..." + NUL)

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
// of the same text without printing it (privacy: the raw text never appears
// in the dump; the per-run font matching results below stand in for it).
uint32_t TextDigest(const char* text, size_t length) {
    uint32_t hash = 2166136261u;
    size_t limit = length < kTextDigestBytes ? length : kTextDigestBytes;
    for (size_t i = 0; i < limit; ++i) {
        hash = (hash ^ static_cast<uint32_t>(static_cast<unsigned char>(text[i]))) * 16777619u;
    }
    return hash;
}

// One dump line, two channels: hilog (ERROR level, tag "Text", persisted by
// DFX) and stderr (for local debugging).
void Emit(const char* line) {
    LOGE("%{public}s", line);
    (void)fprintf(stderr, "%s\n", line);
    (void)fflush(stderr);
}

// One formatted dump line, emitted through Emit(). vsnprintf_s is the
// securec replacement for the banned snprintf (secure-coding standard;
// same library as the memmove_s use in Run.cpp): with count = destMax - 1
// the buffer always ends up NUL-terminated, and should the formatted line
// ever exceed kLineSize, vsnprintf_s keeps the fitting prefix in it.
// Every format string below feeds clamped values (numbers are bounded by
// their printf conversions, strings by precision or by a bounded source
// buffer), so the output always fits; the prefix fallback is best effort,
// like every read on this path.
void EmitLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void EmitLine(const char* fmt, ...) {
    char line[kLineSize];
    va_list args;
    va_start(args, fmt);
    (void)vsnprintf_s(line, sizeof(line), sizeof(line) - 1, fmt, args);
    va_end(args);
    Emit(line);
}

// Renders the first kMaxDumpedGlyphIds shaped glyph IDs of the run as a
// space separated list (with "..." when truncated) into out (NUL
// terminated). Together with the run's family name this is the font
// matching result: the typeface the shaper resolved the run's text to and
// the glyph IDs it produced for it.
// A glyph id is a SkGlyphID (uint16_t), at most "65535 " per id, so the
// glyphIds buffer always holds the whole capped list; the remaining-room
// check before each snprintf_s keeps it below the bound, and a negative
// return (unreachable failure) keeps the prefix written so far.
void FormatGlyphIds(const Run& run, char* out, size_t outSize) {
    constexpr size_t kGlyphIdBytes = 8;  // "65535 " + NUL, with margin
    size_t written = 0;
    out[0] = '\0';
    const auto glyphs = run.glyphs();
    size_t limit = glyphs.size() < kMaxDumpedGlyphIds ? glyphs.size() : kMaxDumpedGlyphIds;
    for (size_t i = 0; i < limit; ++i) {
        if (outSize - written < kGlyphIdBytes) {
            break;
        }
        const int n = snprintf_s(out + written, outSize - written, outSize - written - 1,
                                i + 1 < limit ? "%u " : "%u",
                                static_cast<unsigned>(glyphs[i]));
        if (n < 0) {
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (glyphs.size() > limit && outSize - written > sizeof(" ...")) {
        (void)snprintf_s(out + written, outSize - written, outSize - written - 1, " ...");
    }
}

// Renders a font family request list as '|' separated names (with "..."
// when not all names fit) into out (NUL terminated). The families are the
// font matching priority input; the run table shows the resolved family.
// A name is only written when it fits in full, so snprintf_s never
// truncates and a negative return (unreachable failure) keeps the prefix.
void FormatFontFamilies(const std::vector<SkString>& families, char* out, size_t outSize) {
    size_t written = 0;
    size_t dumped = 0;
    out[0] = '\0';
    for (const auto& family : families) {
        if (outSize - written < 2 || family.size() > outSize - written - 2) {
            break;
        }
        const int n = snprintf_s(out + written, outSize - written, outSize - written - 1,
                                 "%s|", family.c_str());
        if (n < 0) {
            break;
        }
        written += static_cast<size_t>(n);
        ++dumped;
    }
    if (written > 0 && out[written - 1] == '|') {
        out[--written] = '\0';
    }
    if (dumped < families.size() && outSize - written > sizeof("...")) {
        (void)snprintf_s(out + written, outSize - written, outSize - written - 1, "...");
    }
}

// --- style dump ------------------------------------------------------------
// 'tag' identifies the style owner in the output ("style.default",
// "blk[3]"). Only properties that influence the shaping/layout result are
// printed; paint-only inputs (color, decoration, shadows, backgrounds) are
// deliberately left out.

// Font matching inputs of a text style: the requested family priority list,
// explicitly registered typefaces (OHOS: they take precedence over the
// families), size/weight/width/slant, shaping features, font variation
// coordinates and the locale.
void DumpTextStyleFont(const char* tag, const TextStyle& style) {
    char families[kFamiliesBytes];
    FormatFontFamilies(style.getFontFamilies(), families, sizeof(families));
    const auto& fontArgs = style.getFontArguments();
    EmitLine("[TextCrash] %s font: families=[%.164s] typefaces=%zu size=%.1f "
             "weight=%d width=%d slant=%d features=%zu fontArgs=%d coords=%zu locale=%.32s",
             tag, families, style.getFontTypefaces().size(), style.getFontSize(),
             style.getFontStyle().GetWeight(), style.getFontStyle().GetWidth(),
             static_cast<int>(style.getFontStyle().GetSlant()),
             style.getFontFeatureNumber(), fontArgs.has_value() ? 1 : 0,
             fontArgs.has_value() ? fontArgs->getCoordinates().size() : 0,
             style.getLocale().c_str());
}

// Line metrics inputs of a text style: letter/word spacing (advance
// modification), the height multiplier and its inputs/clamps, vertical
// shifts, baseline choice, fake bold (OneLineShaper maps it to
// Font::SetEmbolden, which changes advances), custom symbol handling and
// the placeholder marker.
void DumpTextStyleMetrics(const char* tag, const TextStyle& style) {
    EmitLine("[TextCrash] %s metrics: letterSpacing=%.2f wordSpacing=%.2f height=%.2f "
             "heightOverride=%d halfLeading=%d minLH=%g maxLH=%g lhStyle=%d badge=%d "
             "baseShift=%.2f vAlignShift=%.2f baseline=%d fakeBold=%d customSymbol=%d "
             "placeholder=%d",
             tag, style.getLetterSpacing(), style.getWordSpacing(), style.getHeight(),
             static_cast<int>(style.getHeightOverride()),
             static_cast<int>(style.getHalfLeading()), style.getMinLineHeight(),
             style.getMaxLineHeight(), static_cast<int>(style.getLineHeightStyle()),
             static_cast<int>(style.getTextBadgeType()), style.getBaselineShift(),
             style.getVerticalAlignShift(), static_cast<int>(style.getTextBaseline()),
             static_cast<int>(style.isFakeBoldEnabled()),
             static_cast<int>(style.isCustomSymbol()),
             static_cast<int>(style.isPlaceholder()));
}

// Both style lines, for callers that want the full text style.
void DumpTextStyle(const char* tag, const TextStyle& style) {
    DumpTextStyleFont(tag, style);
    DumpTextStyleMetrics(tag, style);
}

// Layout-affecting paragraph style properties: line limits and ellipsis
// (incl. OHOS ellipsis modality), alignment and direction, height
// multiplier, text height behavior and the OHOS layout behavior switches.
// Indent vectors print their size and first element.
void DumpParagraphStyle(const ParagraphStyle& style) {
    const auto& headIndents = style.getHeadIndents();
    const auto& tailIndents = style.getTailIndents();
    EmitLine("[TextCrash] style: maxLines=%zu ellipsisLen=%zu/%zu ellipsisMod=%d align=%d "
             "dir=%d height=%.2f",
             style.getMaxLines(), style.getEllipsis().size(),
             style.getEllipsisUtf16().size(), static_cast<int>(style.getEllipsisMod()),
             static_cast<int>(style.getTextAlign()),
             static_cast<int>(style.getTextDirection()), style.getHeight());
    EmitLine("[TextCrash] style: hBehavior=%d roundingHack=%d replaceTab=%d hinting=%d "
             "splitRatio=%.2f overflower=%d valign=%d",
             static_cast<int>(style.getTextHeightBehavior()),
             static_cast<int>(style.getApplyRoundingHack()),
             static_cast<int>(style.getReplaceTabCharacters()),
             static_cast<int>(style.hintingIsOn()), style.getTextSplitRatio(),
             static_cast<int>(style.getTextOverflower()),
             static_cast<int>(style.getVerticalAlignment()));
    EmitLine("[TextCrash] style: lineSpacing=%.2f paraSpacing=%.2f endParaSpacing=%d "
             "includeFontPad=%d fallbackLineSpacing=%d firstIndent=%.1f headIndents=%zu/%.1f "
             "tailIndents=%zu/%.1f",
             style.getLineSpacing(), style.getParagraphSpacing(),
             static_cast<int>(style.getIsEndAddParagraphSpacing()),
             static_cast<int>(style.getIncludeFontPadding()),
             static_cast<int>(style.getFallbackLineSpacing()), style.getFirstLineIndent(),
             headIndents.size(), headIndents.empty() ? 0.0 : headIndents[0],
             tailIndents.size(), tailIndents.empty() ? 0.0 : tailIndents[0]);
    EmitLine("[TextCrash] style: autoSpace=%d compressHeadPunc=%d puncOverflow=%d "
             "trailingSpace=%d orphanOpt=%d localeBreak=%d ctrlCharSpacing=%d tab=%d/%.1f",
             static_cast<int>(style.getEnableAutoSpace()),
             static_cast<int>(style.getCompressHeadPunctuation()),
             static_cast<int>(style.getPunctuationOverflow()),
             static_cast<int>(style.getTrailingSpaceOptimized()),
             static_cast<int>(style.getOrphanCharOptimization()),
             static_cast<int>(style.getUseLocaleForTextBreak()),
             static_cast<int>(style.getDisableSpacingForControlChar()),
             static_cast<int>(style.getTextTab().alignment), style.getTextTab().location);
}

// Strut: when enabled it forces the metrics of every line; the strut font
// request (families + weight/width/slant) drives the strut font matching
// and the word break / line break strategy choices shape line breaking.
void DumpStrutStyle(const StrutStyle& strut) {
    char families[kFamiliesBytes];
    FormatFontFamilies(strut.getFontFamilies(), families, sizeof(families));
    EmitLine("[TextCrash] strut: enabled=%d forceHeight=%d heightOverride=%d halfLeading=%d "
             "size=%.1f height=%.2f leading=%.2f weight=%d width=%d slant=%d wordBreak=%d "
             "lineBreak=%d families=[%.164s]",
             static_cast<int>(strut.getStrutEnabled()),
             static_cast<int>(strut.getForceStrutHeight()),
             static_cast<int>(strut.getHeightOverride()),
             static_cast<int>(strut.getHalfLeading()), strut.getFontSize(),
             strut.getHeight(), strut.getLeading(), strut.getFontStyle().GetWeight(),
             strut.getFontStyle().GetWidth(),
             static_cast<int>(strut.getFontStyle().GetSlant()),
             static_cast<int>(strut.getWordBreakType()),
             static_cast<int>(strut.getLineBreakStrategy()), families);
}

// --- dump sections ---------------------------------------------------------
// Each section prints only what its own lines need, and every loop is
// bounded, so a healthy paragraph produces a bounded, deterministic report
// (a corrupted one may crash inside; acceptable, see the block comment
// above).

// Identity, state, text digest and the five table counts.
// The non-const internal accessors below are intentional: they are the
// only public way to reach these tables from outside the class.
void DumpSummary(ParagraphImpl& paragraph) {
    const auto text = paragraph.text();
    EmitLine("[TextCrash] paragraph=%p state=%s textLen=%zu digest=0x%08x",
             static_cast<const void*>(&paragraph), StateName(paragraph.state()),
             text.size(), TextDigest(text.data(), text.size()));

    EmitLine("[TextCrash] counts: runs=%zu clusters=%zu blocks=%zu placeholders=%zu "
             "lines=%d lineNumber=%zu layoutRawWidth=%.1f",
             paragraph.runs().size(), paragraph.clusters().size(), paragraph.styles().size(),
             paragraph.placeholders().size(), paragraph.lines().size(),
             paragraph.lineNumber(), paragraph.getLayoutRawWidth());
}

// Run table: text/cluster ranges reveal a runIndex that fell off the end
// (e.g. a stale cluster->runIndex after fRuns was rebuilt). family and
// glyphIds are the font matching result for the run's text: the family
// the shaper resolved it to and the glyph IDs it produced. GetFamilyName
// allocates (std::string) — the one deliberate exception to the
// no-allocation constraint, best effort like every paragraph read here.
void DumpRunTable(SkSpan<Run> runs) {
    for (size_t i = 0; i < runs.size() && i < static_cast<size_t>(kMaxDumpedRuns); ++i) {
        const Run& run = runs[i];
        const auto typeface = run.font().GetTypeface();
        char glyphIds[kMaxDumpedGlyphIds * 6 + 8];  // "65535 " per id + "..." + NUL
        FormatGlyphIds(run, glyphIds, sizeof(glyphIds));
        EmitLine("[TextCrash] run[%zu/%zu]: text[%zu-%zu) cluster[%zu-%zu) glyphs=%zu "
                 "family=%.64s glyphIds=[%s] ltr=%d placeholder=%d ellipsis=%d",
                 i, runs.size(), run.textRange().start, run.textRange().end,
                 run.clusterRange().start, run.clusterRange().end, run.size(),
                 typeface ? typeface->GetFamilyName().c_str() : "null", glyphIds,
                 static_cast<int>(run.leftToRight()),
                 static_cast<int>(run.isPlaceholder()), static_cast<int>(run.isEllipsis()));
    }
    if (runs.size() > static_cast<size_t>(kMaxDumpedRuns)) {
        EmitLine("[TextCrash] ... %zu more runs truncated",
                 runs.size() - static_cast<size_t>(kMaxDumpedRuns));
    }
}

// Block table: block ranges beyond textLen are a classic root cause for
// downstream index confusion. Each block's full layout-affecting style is
// dumped (font matching inputs + line metrics inputs); blocks sharing a
// style repeat it, which is accepted for the sake of locality.
void DumpBlockTable(SkSpan<Block> blocks) {
    for (size_t i = 0; i < blocks.size() && i < static_cast<size_t>(kMaxDumpedBlocks); ++i) {
        const Block& block = blocks[i];
        char tag[24];  // "blk[4294967295]" + NUL
        (void)snprintf_s(tag, sizeof(tag), sizeof(tag) - 1, "blk[%zu]", i);
        EmitLine("[TextCrash] %s/%zu: text[%zu-%zu)", tag, blocks.size(),
                 block.fRange.start, block.fRange.end);
        DumpTextStyle(tag, block.fStyle);
    }
    if (blocks.size() > static_cast<size_t>(kMaxDumpedBlocks)) {
        EmitLine("[TextCrash] ... %zu more blocks truncated",
                 blocks.size() - static_cast<size_t>(kMaxDumpedBlocks));
    }
}

// Line table: the run index range each line believes it owns.
void DumpLineTable(SharedTextLineArray& lines) {
    for (int i = 0; i < lines.size() && i < kMaxDumpedLines; ++i) {
        auto lineRuns = lines[i].getLineAllRuns();
        if (lineRuns.empty()) {
            EmitLine("[TextCrash] line[%d/%d]: no runs", i, lines.size());
        } else {
            EmitLine("[TextCrash] line[%d/%d]: runs[%zu-%zu] runCount=%d",
                     i, lines.size(), lineRuns.front(), lineRuns.back(), lineRuns.size());
        }
    }
    if (lines.size() > kMaxDumpedLines) {
        EmitLine("[TextCrash] ... %d more lines truncated", lines.size() - kMaxDumpedLines);
    }
}

// Tail clusters: runByCluster() reaches run() through cluster->runIndex,
// so the last clusters are the most likely source of a bad index.
void DumpTailClusters(SkSpan<Cluster> clusters) {
    if (clusters.empty()) {
        return;
    }
    const size_t from = clusters.size() > static_cast<size_t>(kMaxDumpedTailClusters)
                              ? clusters.size() - static_cast<size_t>(kMaxDumpedTailClusters)
                              : 0;
    for (size_t i = from; i < clusters.size(); ++i) {
        const Cluster& cluster = clusters[i];
        EmitLine("[TextCrash] cluster[%zu/%zu]: text[%zu-%zu) run=%zu",
                 i, clusters.size(), cluster.textRange().start, cluster.textRange().end,
                 cluster.runIndex());
    }
}

// The dump itself: the sections in a fixed order. Only public/internal
// getters of ParagraphImpl are used (see each section above).
void DumpParagraph(ParagraphImpl& paragraph) {
    DumpSummary(paragraph);
    const auto& style = paragraph.paragraphStyle();
    DumpParagraphStyle(style);
    DumpStrutStyle(style.getStrutStyle());
    DumpTextStyle("style.default", style.getTextStyle());
    DumpRunTable(paragraph.runs());
    DumpBlockTable(paragraph.styles());
    DumpLineTable(paragraph.lines());
    DumpTailClusters(paragraph.clusters());
}

}  // namespace

void ReportFatalBounds(const char* where, size_t index, size_t size,
                       ParagraphImpl& paragraph) {
    if (Dumping().exchange(true)) {
        // A dump is already in flight: the original report wins, and the
        // trap that follows ends the process anyway.
        return;
    }

    EmitLine("[TextCrash] fatal out-of-bounds access in %s: index(%zu) >= size(%zu)",
             where != nullptr ? where : "?", index, size);

    DumpParagraph(paragraph);
}

}  // namespace crashdump

}  // namespace textlayout
}  // namespace skia

#endif  // ENABLE_TEXT_ENHANCE
