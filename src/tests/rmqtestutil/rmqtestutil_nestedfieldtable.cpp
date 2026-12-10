// Copyright 2026 Bloomberg Finance L.P.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <rmqtestutil_nestedfieldtable.h>

namespace BloombergLP {
namespace rmqtestutil {

bsl::shared_ptr<rmqt::FieldTable> makeNestedFieldTable(int nestedLevels)
{
    bsl::shared_ptr<rmqt::FieldTable> table =
        bsl::make_shared<rmqt::FieldTable>();
    for (int level = 0; level < nestedLevels; ++level) {
        bsl::shared_ptr<rmqt::FieldTable> outer =
            bsl::make_shared<rmqt::FieldTable>();
        (*outer)["nested"] = rmqt::FieldValue(table);
        table              = outer;
    }
    return table;
}

} // namespace rmqtestutil
} // namespace BloombergLP
