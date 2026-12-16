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

from collections import defaultdict
from dataclasses import dataclass
from random import Random

from . import method_unification as mu
from . import method_weights as mw
from . import methods as m
from .generators import Gen

type SelectorMethods = tuple[mw.WeightedSelector, tuple[m.Method, ...]]

DEFAULT_MAX_BURST_LENGTH = 1000


@dataclass(frozen=True, slots=True)
class Stop:
    pass


@dataclass(frozen=True, slots=True)
class MethodSampler(Gen[m.Method | Stop]):
    matched_by_weighted_selector: tuple[SelectorMethods, ...]
    stop_weight: int

    def __post_init__(self) -> None:
        if self.stop_weight <= 0:
            raise mw.BadWeight(f"stop needs a positive weight: {self.stop_weight}")

    def from_randomness(self, randomness: Random) -> m.Method | Stop:
        groups: tuple[tuple[m.Method | Stop, ...], ...] = (
            *(matched for _, matched in self.matched_by_weighted_selector),
            (Stop(),),
        )
        weights = (
            *(ws.weight for ws, _ in self.matched_by_weighted_selector),
            self.stop_weight,
        )

        [group] = randomness.choices(groups, weights=weights)
        return randomness.choice(group)


def methods_by_weighted_selector(
    methods: tuple[m.Method, ...], weighted_selectors: tuple[mw.WeightedSelector, ...]
) -> tuple[SelectorMethods, ...]:
    matched_by_selector: list[SelectorMethods] = []

    remaining_by_kind: defaultdict[type[m.Method], list[m.Method]] = defaultdict(list)
    for method in methods:
        remaining_by_kind[type(method)].append(method)

    for ws in weighted_selectors:
        # take all the methods we can match by unifying with the selector
        # partition to those that could unify and those that couldn't
        matched: list[m.Method] = []
        unmatched: list[m.Method] = []
        for method in remaining_by_kind[type(ws.selector)]:
            if mu.unifiable(ws.selector, method):
                matched.append(method)
            else:
                unmatched.append(method)

        remaining_by_kind[type(ws.selector)] = unmatched
        matched_by_selector.append((ws, tuple(matched)))

    return tuple(matched_by_selector)


def make_sampler(
    methods: tuple[m.Method, ...],
    weighted_selectors: tuple[mw.WeightedSelector, ...],
    stop_weight: int,
) -> MethodSampler:
    effective_wss = (
        *weighted_selectors,
        *mw.implicit_weighted_selectors(m.distinct_kinds(methods)),
    )
    return MethodSampler(
        tuple(
            (ws, matched)
            for ws, matched in methods_by_weighted_selector(methods, effective_wss)
            if ws.weight > 0 and matched
        ),
        stop_weight,
    )
