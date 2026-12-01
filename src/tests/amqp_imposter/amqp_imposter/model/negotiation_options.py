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

from dataclasses import dataclass

from ..helpers.nonempty_tuple import NonEmptyTuple
from .constants import DEFAULT_LOCALES, DEFAULT_MECHANISMS
from .domains import Long, Short, ShortStr
from .method_fields import Table

CAPABILITIES = ShortStr("capabilities")
PUBLISHER_CONFIRMS = ShortStr("publisher_confirms")
BASIC_NACK = ShortStr("basic.nack")
CONSUMER_CANCEL_NOTIFY = ShortStr("consumer_cancel_notify")


@dataclass(frozen=True, slots=True)
class Capabilities:
    publisher_confirms: bool
    basic_nack: bool
    consumer_cancel_notify: bool


DEFAULT_CAPABILITIES = Capabilities(
    publisher_confirms=True, basic_nack=True, consumer_cancel_notify=True
)


@dataclass(frozen=True, slots=True)
class Tunables:
    channel_max: Short
    frame_max: Long
    heartbeat: Short


DEFAULT_TUNABLES = Tunables(
    channel_max=Short(2047), frame_max=Long(131072), heartbeat=Short(0)
)


@dataclass(frozen=True, slots=True)
class NegotiationOptions:
    """
    Configures what the server offers in ConnectionStart and ConnectionTune.
    """

    mechanisms: NonEmptyTuple[str] = DEFAULT_MECHANISMS
    locales: NonEmptyTuple[str] = DEFAULT_LOCALES
    capabilities: Capabilities = DEFAULT_CAPABILITIES
    tunables: Tunables = DEFAULT_TUNABLES


DEFAULT_NEGOTIATION_OPTIONS = NegotiationOptions()


def server_properties_of(capabilities: Capabilities) -> Table:
    return Table(
        {
            CAPABILITIES: Table(
                {
                    PUBLISHER_CONFIRMS: capabilities.publisher_confirms,
                    BASIC_NACK: capabilities.basic_nack,
                    CONSUMER_CANCEL_NOTIFY: capabilities.consumer_cancel_notify,
                }
            )
        }
    )


def client_capabilities_of(client_properties: Table) -> Capabilities:
    match client_properties.get(CAPABILITIES):
        case frozendict() as capabilities:
            return Capabilities(
                publisher_confirms=capabilities.get(PUBLISHER_CONFIRMS) is True,
                basic_nack=capabilities.get(BASIC_NACK) is True,
                consumer_cancel_notify=capabilities.get(CONSUMER_CANCEL_NOTIFY) is True,
            )
        case _:
            return Capabilities(
                publisher_confirms=False, basic_nack=False, consumer_cancel_notify=False
            )


def intersect_capabilities(server: Capabilities, client: Capabilities) -> Capabilities:
    return Capabilities(
        publisher_confirms=server.publisher_confirms and client.publisher_confirms,
        basic_nack=server.basic_nack and client.basic_nack,
        consumer_cancel_notify=server.consumer_cancel_notify
        and client.consumer_cancel_notify,
    )
