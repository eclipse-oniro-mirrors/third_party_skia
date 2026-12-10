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

// OHOS: crash-time dump of the paragraph state for skparagraph.
//
// An out-of-bounds SkTArray access in a release build crashes with no
// clue about the text or styles that caused it. So the skparagraph
// accessors (run(), cluster(), block(), clusterIndex(), getUTF16Index(),
// the Run glyph tables, the clusterization writes, ...) fetch elements
// with at(index, hook) instead of plain indexing: on a bad index the hook
// — the dump declared here — writes the text digest, all layout-affecting
// styles, the run/cluster/block/line tables and the counts to
// hilog/stderr, and the process then crashes exactly as it would have
// without the dump (same trap, same stack signature). The happy path is
// not slower: at(index, hook) performs the same single bounds check plain
// operator[] always did, the hook only runs on the bad path.
//
// Core skia only gains two #ifdef'd overloads — sk_collection_check_bounds
// with a hook in SkAssert.h and at() with a hook in SkTArray.h — so builds
// without ENABLE_TEXT_ENHANCE are unchanged. Sites that already handle a
// bad index gracefully (e.g. Run::posX) and SkSpan indexing (no at()
// there) are not hooked.

#ifdef ENABLE_TEXT_ENHANCE

#include <cstddef>

namespace skia {
namespace textlayout {

class ParagraphImpl;

namespace crashdump {

// Dumps 'paragraph' for a fatal out-of-bounds access, then returns — the
// caller traps right after, the dump never prevents the crash. A call
// while a dump is already running is ignored.
void ReportFatalBounds(const char* where, size_t index, size_t size,
                       ParagraphImpl& paragraph);

}  // namespace crashdump
}  // namespace textlayout
}  // namespace skia

#endif  // ENABLE_TEXT_ENHANCE
#endif  // ParagraphCrashDump_DEFINED
