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

from abc import ABC, abstractmethod
from collections.abc import Callable
from dataclasses import dataclass
from random import Random

from ..helpers.nonempty_tuple import NonEmptyTuple

SEED_BITS = 64

INTERESTING_DRAW_SHARE = 0.3

UTF8_CODE_POINTS_BY_OCTETS = (
    (1, range(0x01, 0x80)),
    (2, range(0x80, 0x800)),
    (3, range(0x800, 0xD800)),
    (3, range(0xE000, 0x10000)),
    (4, range(0x10000, 0x110000)),
)


class BadBounds(ValueError):
    pass


@dataclass(frozen=True, slots=True)
class GenState:
    seed: int

    def advance(self) -> GenState:
        seed_randomness = Random(self.seed)
        return GenState(seed_randomness.getrandbits(SEED_BITS))

    def generate[T](self, from_randomness: Callable[[Random], T]) -> tuple[T, GenState]:
        randomness = Random(self.seed)
        return from_randomness(randomness), GenState(randomness.getrandbits(SEED_BITS))


DEFAULT_GEN_STATE = GenState(0)


def draw_biased_int(
    randomness: Random,
    min_value: int,
    max_value: int,
    interesting_values: tuple[int, ...],
) -> int:
    interesting = sorted(
        {
            value
            for value in (
                min_value,
                min_value + 1,
                max_value - 1,
                max_value,
                *interesting_values,
            )
            if min_value <= value <= max_value
        }
    )

    if randomness.random() < INTERESTING_DRAW_SHARE:
        return randomness.choice(interesting)
    else:
        return randomness.randint(min_value, max_value)


class Gen[T](ABC):
    __slots__ = ()

    @abstractmethod
    def from_randomness(self, randomness: Random) -> T: ...

    def generate(self, gen_state: GenState) -> tuple[T, GenState]:
        return gen_state.generate(self.from_randomness)


@dataclass(frozen=True, slots=True)
class Constant[T](Gen[T]):
    value: T

    def from_randomness(self, randomness: Random) -> T:
        return self.value

    def generate(self, gen_state: GenState) -> tuple[T, GenState]:
        return self.value, gen_state


@dataclass(frozen=True, slots=True)
class Choice[T](Gen[T]):
    choices: NonEmptyTuple[T]

    def from_randomness(self, randomness: Random) -> T:
        return randomness.choice(self.choices)


@dataclass(frozen=True, slots=True)
class OneOf[T](Gen[T]):
    gens: NonEmptyTuple[Gen[T]]

    def from_randomness(self, randomness: Random) -> T:
        return randomness.choice(self.gens).from_randomness(randomness)


@dataclass(frozen=True, slots=True)
class RangedInt[T: int](Gen[T]):
    domain: type[T]
    min_value: int
    max_value: int
    interesting_values: tuple[int, ...] = ()

    def __post_init__(self) -> None:
        if self.min_value > self.max_value:
            raise BadBounds(f"bad range: [{self.min_value}, {self.max_value}]")

    def from_randomness(self, randomness: Random) -> T:
        return self.domain(
            draw_biased_int(
                randomness, self.min_value, self.max_value, self.interesting_values
            )
        )


@dataclass(frozen=True, slots=True)
class NonzeroChance(Gen[bool]):
    chance: float

    def __post_init__(self) -> None:
        if not 0 < self.chance <= 1:
            raise BadBounds(f"chance outside (0, 1]: {self.chance}")

    def from_randomness(self, randomness: Random) -> bool:
        return randomness.random() < self.chance


@dataclass(frozen=True, slots=True)
class RandomBytes(Gen[bytes]):
    min_length: int
    max_length: int

    def __post_init__(self) -> None:
        if self.min_length < 0 or self.min_length > self.max_length:
            raise BadBounds(f"bad range: [{self.min_length}, {self.max_length}]")

    def from_randomness(self, randomness: Random) -> bytes:
        return randomness.randbytes(
            draw_biased_int(randomness, self.min_length, self.max_length, ())
        )


@dataclass(frozen=True, slots=True)
class RandomAlphabetText[T: str](Gen[T]):
    domain: type[T]
    alphabet: str
    min_length: int
    max_length: int

    def __post_init__(self) -> None:
        if self.min_length < 0 or self.min_length > self.max_length:
            raise BadBounds(f"bad range: [{self.min_length}, {self.max_length}]")

    def from_randomness(self, randomness: Random) -> T:
        length = draw_biased_int(randomness, self.min_length, self.max_length, ())
        return self.domain("".join(randomness.choices(self.alphabet, k=length)))


@dataclass(frozen=True, slots=True)
class RandomText[T: str](Gen[T]):
    domain: type[T]
    min_octets: int
    max_octets: int

    def __post_init__(self) -> None:
        if self.min_octets < 0 or self.min_octets > self.max_octets:
            raise BadBounds(f"bad range: [{self.min_octets}, {self.max_octets}]")

    def from_randomness(self, randomness: Random) -> T:
        octets_left = draw_biased_int(randomness, self.min_octets, self.max_octets, ())
        characters: list[str] = []

        while octets_left:
            octets, code_points = randomness.choice(
                [
                    entry
                    for entry in UTF8_CODE_POINTS_BY_OCTETS
                    if entry[0] <= octets_left
                ]
            )
            characters.append(chr(randomness.choice(code_points)))
            octets_left -= octets

        return self.domain("".join(characters))
