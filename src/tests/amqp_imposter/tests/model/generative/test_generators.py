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

import unicodedata
from collections import Counter

import pytest

from amqp_imposter.model import GenState
from amqp_imposter.model import domains as d
from amqp_imposter.model import generators as g
from amqp_imposter.model import method_fields as mf
from amqp_imposter.model.constants import (
    HEADER_DEPTH_MAX,
    NAME_ALPHABET,
    NAME_MAX,
)

STATE = GenState(12345)
SAMPLES = 200
DEPTH_SAMPLES = 1000


def table_value_depth(value: mf.TableValue) -> int:
    match value:
        case frozendict():
            return 1 + max(map(table_value_depth, value.values()), default=0)
        case tuple():
            return 1 + max(map(table_value_depth, value), default=0)
        case _:
            return 0


def headers_depth(headers: mf.Table) -> int:
    return max(map(table_value_depth, headers.values()), default=0)


def test_comparable() -> None:
    assert g.RandomBytes(0, 64) == g.RandomBytes(0, 64)
    assert g.RandomBytes(0, 64) != g.RandomBytes(0, 32)
    assert g.RandomText(d.ShortStr, 1, 4) != g.RandomText(d.ShortStr, 1, 8)


def test_hashable() -> None:
    assert len({g.RandomBytes(0, 64), g.RandomBytes(0, 64), g.RandomBytes(0, 32)}) == 2


def test_pure() -> None:
    assert g.RandomBytes(1, 8).generate(STATE) == g.RandomBytes(1, 8).generate(STATE)


def test_advance() -> None:
    _, gen_state = g.RangedInt(d.Octet, 1, 2).generate(STATE)

    assert gen_state != STATE


def test_constant() -> None:
    assert g.Constant(b"k").generate(STATE) == (b"k", STATE)


def test_advance_diverges() -> None:
    states = [STATE]
    for _ in range(SAMPLES - 1):
        states.append(states[-1].advance())

    assert len(set(states)) == SAMPLES


def test_int_within_range() -> None:
    drawn = {
        g.RangedInt(d.Octet, 3, 7).generate(GenState(seed))[0]
        for seed in range(SAMPLES)
    }

    assert drawn == set(range(3, 8))


def test_int_hits_endpoints_and_interesting_values() -> None:
    gen = g.RangedInt(
        d.SignedLongLong,
        d.SignedLongLong.MIN,
        d.SignedLongLong.MAX,
        (0, 2**31, 2**64),
    )
    drawn = {gen.generate(GenState(seed))[0] for seed in range(SAMPLES)}

    assert all(d.SignedLongLong.MIN <= value <= d.SignedLongLong.MAX for value in drawn)
    assert {
        d.SignedLongLong.MIN,
        d.SignedLongLong.MIN + 1,
        0,
        2**31,
        d.SignedLongLong.MAX - 1,
        d.SignedLongLong.MAX,
    } <= drawn


def test_int_in_singleton_range() -> None:
    assert {
        g.RangedInt(d.Octet, 3, 3).generate(GenState(seed))[0]
        for seed in range(SAMPLES)
    } == {3}


def test_bytes_within_range() -> None:
    sizes = {
        len(g.RandomBytes(2, 5).generate(GenState(seed))[0]) for seed in range(SAMPLES)
    }

    assert sizes == set(range(2, 6))


def test_random_text_within_octet_bounds() -> None:
    octet_lengths = {
        len(g.RandomText(d.ShortStr, 2, 5).generate(GenState(seed))[0].encode())
        for seed in range(SAMPLES)
    }

    assert octet_lengths == set(range(2, 6))


def test_random_text_is_varied_utf8() -> None:
    texts = [mf.GEN_SHORTSTR.generate(GenState(seed))[0] for seed in range(SAMPLES)]
    octet_lengths = {len(text.encode()) for text in texts}

    assert max(octet_lengths) == d.ShortStr.MAX_OCTETS
    assert min(octet_lengths) == 0
    assert any(len(text.encode()) > len(text) for text in texts)
    assert any(unicodedata.category(one) == "Cc" for text in texts for one in text)
    assert "\x00" not in "".join(texts)


def test_names_use_name_alphabet() -> None:
    names = [
        mf.GEN_NONEMPTY_NAME.generate(GenState(seed))[0] for seed in range(SAMPLES)
    ]

    assert all(0 < len(name) <= NAME_MAX for name in names)
    assert set("".join(names)) <= set(NAME_ALPHABET)


def test_even_chance_gives_both() -> None:
    assert {
        g.NonzeroChance(0.5).generate(GenState(seed))[0] for seed in range(SAMPLES)
    } == {True, False}


def test_certain_chance() -> None:
    assert all(
        g.NonzeroChance(1).generate(GenState(seed))[0] for seed in range(SAMPLES)
    )


def test_bad_bounds() -> None:
    with pytest.raises(g.BadBounds):
        g.RangedInt(d.Octet, 5, 1)
    with pytest.raises(g.BadBounds):
        g.NonzeroChance(0)
    with pytest.raises(g.BadBounds):
        g.NonzeroChance(1.5)
    with pytest.raises(g.BadBounds):
        g.RandomBytes(5, 1)
    with pytest.raises(g.BadBounds):
        g.RandomText(d.ShortStr, -1, 1)
    with pytest.raises(g.BadBounds):
        g.RandomAlphabetText(d.ShortStr, NAME_ALPHABET, 2, 1)


def test_header_depths_reach_both_extremes() -> None:
    headers = [
        mf.GEN_MESSAGE_HEADERS.generate(GenState(seed))[0]
        for seed in range(DEPTH_SAMPLES)
    ]
    depths = Counter(map(headers_depth, headers))

    assert max(map(len, headers)) > 3
    assert max(depths) == HEADER_DEPTH_MAX
    assert depths[0] > DEPTH_SAMPLES * 0.05
    assert depths[HEADER_DEPTH_MAX] > DEPTH_SAMPLES * 0.05
