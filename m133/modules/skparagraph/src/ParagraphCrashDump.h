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
// This header declares the skparagraph side of the OHOS fatal-dump hook that
// core skia calls (SkInstallFatalCollectionDump) right before the trap:
// while a paragraph is being processed (tracked by ParagraphScope, installed
// at every ParagraphImpl public entry point), its state is dumped to hilog
// and stderr, so the fault log around the crash carries the data needed to
// reproduce the failure: text digest, run/cluster/block tables (runs carry
// the font matching result: family name + glyph IDs), counts and the
// internal state-machine phase.
//
// Cost on the happy path: one predictable compare+branch in the hot
// accessors plus a pointer store per public entry point.

#ifdef ENABLE_TEXT_ENHANCE

#include <cstddef>

namespace skia {
namespace textlayout {

class ParagraphImpl;

namespace crashdump {

// Dumps the state of 'paragraph' (or, when null, the paragraph tracked by
// the current thread's ParagraphScope / the last paragraph that entered a
// scope on any thread) for a fatal out-of-bounds collection access, then
// returns. The caller is expected to trap immediately afterwards; the crash
// itself is not prevented by design. Re-entrant calls are suppressed, so a
// second bounds failure raised by the dump does not recurse.
void ReportFatalBounds(const char* where, size_t index, size_t size,
                       ParagraphImpl* paragraph);

// Callback installed into core skia (SkAssert.h) at library load time.
void OnFatalCollectionBounds(size_t index, size_t size);

// Tracks the paragraph currently being processed by a ParagraphImpl public
// entry point so that fatal container traps deep inside can be attributed to
// it. Nested scopes are supported (the previous state is restored on exit).
// 'phase' must be a string literal ("layout", "paint", "query", ...).
class ParagraphScope {
public:
    ParagraphScope(ParagraphImpl* paragraph, const char* phase);
    ~ParagraphScope();
    ParagraphScope(const ParagraphScope&) = delete;
    ParagraphScope& operator=(const ParagraphScope&) = delete;

private:
    ParagraphImpl* fPrev;
    const char* fPrevPhase;
};

}  // namespace crashdump
}  // namespace textlayout
}  // namespace skia

#endif  // ENABLE_TEXT_ENHANCE
#endif  // ParagraphCrashDump_DEFINED
