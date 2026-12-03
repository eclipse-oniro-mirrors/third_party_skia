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

#ifndef ParagraphCrashDump_DEFINED
#define ParagraphCrashDump_DEFINED

// OHOS extension: crash-time paragraph state dump for skparagraph.
//
// Background: every SkTArray/SkSpan/SkTDArray operator[] goes through
// sk_collection_check_bounds (include/private/base/SkAssert.h), which traps
// the process on an out-of-bounds index with no diagnostics at all in release
// builds. ParagraphImpl::run(RunIndex) is the typical entry into that path.
//
// This header declares the dump called by the accessor prechecks in
// ParagraphImpl (run(), cluster(), block(); runByCluster() funnels through
// the first two). When one of these funnel points is about to index out of
// bounds, the paragraph's state is dumped to hilog and stderr right before
// the trapping access, so the fault log around the crash carries the data
// needed to reproduce the failure: text digest, every layout-affecting
// property of the paragraph style (incl. strut and default text style)
// and of each block's text style, run/cluster/block/line tables (runs
// carry the font matching result: family name + glyph IDs), counts and
// the internal state-machine phase.
//
// The whole mechanism lives inside the skparagraph module; core skia is not
// involved and stays untouched. Crash semantics are unchanged: the offending
// fRuns[i]/fClusters[i]/fTextStyles[i] access still happens right after the
// dump returns, with the same index at the same place, so the faultlog stack
// signature is exactly what it would be without this feature. The prechecks
// cover the funnel points where stale cross-table indexes (cluster->runIndex,
// textIndex->clusterIndex, blockIndex) surface; other direct indexing sites
// in skparagraph are not covered and can be given the same precheck pattern
// one by one as field data demands.
//
// Cost on the happy path: one predictable compare+branch in the hot
// accessors.

#ifdef ENABLE_TEXT_ENHANCE

#include <cstddef>

namespace skia {
namespace textlayout {

class ParagraphImpl;

namespace crashdump {

// Dumps 'paragraph' for a fatal out-of-bounds collection access, then
// returns. The caller is expected to trap immediately afterwards in the
// crashing access itself; the crash is not prevented by design. Re-entrant
// calls are suppressed, so a precheck hit while a dump is already in flight
// does not produce a second dump.
void ReportFatalBounds(const char* where, size_t index, size_t size,
                       ParagraphImpl& paragraph);

}  // namespace crashdump
}  // namespace textlayout
}  // namespace skia

#endif  // ENABLE_TEXT_ENHANCE
#endif  // ParagraphCrashDump_DEFINED
