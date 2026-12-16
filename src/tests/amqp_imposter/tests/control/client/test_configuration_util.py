# Copyright 2026 Bloomberg Finance L.P.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import pytest

from amqp_imposter.control import client as cl
from amqp_imposter.control import config_proto as cp
from amqp_imposter.control import method_proto as mp
from amqp_imposter.control.v1 import imposter_pb2 as pb
from amqp_imposter.model import methods as m

from ...helpers import concrete, filled


def test_wrap_selector_method() -> None:
    for field in pb.Selector.DESCRIPTOR.oneofs_by_name["method"].fields:
        method = getattr(pb.Selector(), field.name)

        assert cl.selector(method) == pb.Selector(**{field.name: method})


def test_wrap_pattern_method() -> None:
    for field in pb.Pattern.DESCRIPTOR.oneofs_by_name["method"].fields:
        method = getattr(pb.Pattern(), field.name)

        assert cl.pattern(method) == pb.Pattern(**{field.name: method})


@pytest.mark.parametrize("seed", range(10))
@pytest.mark.parametrize("kind", m.METHOD_KINDS, ids=lambda k: k.__name__)
def test_pattern_matches_same_kind(kind: type[m.Method], seed: int) -> None:
    ((_, method),) = mp.to_proto(concrete(kind, seed)).ListFields()

    for pattern in (kind(), filled(kind), concrete(kind, seed)):
        ((_, pattern_method),) = cp.pattern_to_proto(pattern).ListFields()
        assert cl.pattern_matches(pattern_method, method)

    for other_kind in m.METHOD_KINDS:
        if other_kind is not kind:
            ((_, pattern_method),) = cp.pattern_to_proto(other_kind()).ListFields()
            assert not cl.pattern_matches(pattern_method, method)


def test_pattern_does_not_match_different_field() -> None:
    assert not cl.pattern_matches(
        pb.BasicRejectPattern(requeue=False),
        pb.BasicReject(delivery_tag=3, requeue=True),
    )
