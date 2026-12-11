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

// The crash-time paragraph state dump declared in ParagraphCrashDump.h
// (see that header for the rationale). This code runs while the process is
// dying, so it sticks to fixed buffers and best-effort reads.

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
// This code runs on the way into a fatal trap, so:
//  - a dump already in flight must not start a second one;
//  - no allocations of our own (fixed buffers + securec formatters; the
//    family-name lookup is the one exception, best effort);
//  - paragraph reads are best effort — if the data is corrupt the dump may
//    crash too, the faultlogger still gets the original stack.
// ============================================================================
namespace crashdump {

namespace {

// One dump at a time. Never reset — the caller traps right after anyway.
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

// Hash of the text (capped window): same text, same hash, without printing
// the text itself.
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

// One formatted dump line. Uses the securec formatter; if a line ever
// outgrows kLineSize the fitting prefix is kept.
void EmitLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void EmitLine(const char* fmt, ...) {
    char line[kLineSize];
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf_s(line, sizeof(line), sizeof(line) - 1, fmt, args);
    va_end(args);
    if (n < 0 && line[0] == '\0') {
        Emit("[TextCrash] <format failed>");
        return;
    }
    Emit(line);
}

// The run's first glyph IDs as a space separated list (capped, "..." when
// truncated). With the family name this is the font matching result.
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

// The requested family list as 'a|b|c' ("..." when truncated).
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
// 'tag' names the style owner ("style.default", "blk[3]"). Only properties
// that change shaping/layout are printed, no paint-only inputs.

// Font matching inputs of a text style.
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

// Line metrics inputs of a text style.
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

// Layout-affecting paragraph style properties.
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

// Strut: forces the metrics of every line when enabled.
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
// Every loop below is bounded, so the report has a fixed size cap.

// Identity, state, text digest and the table counts.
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

// Run table: the ranges reveal a stale runIndex; family + glyphIds are the
// font matching result. GetFamilyName allocates — the one exception to the
// no-allocation rule, best effort.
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

// Block table: ranges beyond textLen are a classic root cause of later
// index confusion.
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
// so the last clusters are the likeliest source of a bad index.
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

// The dump itself: fixed section order.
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
        // A dump is already in flight — the first one wins.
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
