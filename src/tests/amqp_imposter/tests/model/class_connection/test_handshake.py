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

from dataclasses import replace

from amqp_imposter.model import (
    DEFAULT_NEGOTIATION_OPTIONS,
    Capabilities,
    NegotiationOptions,
    Tunables,
    Unrepresentable,
    constants,
)
from amqp_imposter.model import domains as d
from amqp_imposter.model import method_fields as mf
from amqp_imposter.model import methods as m

from ..helpers import (
    channelled,
    connection_errors,
    consume,
    deliver,
    error_replies_to,
    greeted,
    lookup_unique_sendable,
    opening,
    publish,
    receive_unwrap,
    send_unwrap,
    start_ok_of,
    subsets_any_sendable,
    tune_ok_of,
    tuned,
    tuning,
)

NEGOTIATION_OPTIONS = NegotiationOptions(
    mechanisms=("EXTERNAL", "PLAIN"),
    locales=("en_GB",),
    capabilities=Capabilities(
        publisher_confirms=False, basic_nack=False, consumer_cancel_notify=False
    ),
    tunables=Tunables(
        channel_max=d.Short(7),
        frame_max=d.Long(constants.FRAME_MIN_FLOOR),
        heartbeat=d.Short(60),
    ),
)


def test_start_with_options() -> None:
    start = lookup_unique_sendable(greeted(NEGOTIATION_OPTIONS), m.ConnectionStart)

    assert start == m.ConnectionStart(
        version_major=constants.PROTOCOL_MAJOR,
        version_minor=constants.PROTOCOL_MINOR,
        server_properties=mf.Table(
            {
                d.ShortStr("capabilities"): mf.Table(
                    {
                        d.ShortStr("publisher_confirms"): False,
                        d.ShortStr("basic.nack"): False,
                        d.ShortStr("consumer_cancel_notify"): False,
                    }
                )
            }
        ),
        mechanisms=NEGOTIATION_OPTIONS.mechanisms,
        locales=NEGOTIATION_OPTIONS.locales,
    )


def test_tune_with_options() -> None:
    tune = lookup_unique_sendable(tuning(NEGOTIATION_OPTIONS), m.ConnectionTune)

    assert tune == m.ConnectionTune(
        channel_max=NEGOTIATION_OPTIONS.tunables.channel_max,
        frame_max=NEGOTIATION_OPTIONS.tunables.frame_max,
        heartbeat=NEGOTIATION_OPTIONS.tunables.heartbeat,
    )


def test_start_ok_enables_tune() -> None:
    assert subsets_any_sendable(tuning(), m.ConnectionTune)


def test_tune_ok_enables_open() -> None:
    server = tuned(NEGOTIATION_OPTIONS)

    receive_unwrap(server, m.ConnectionOpen())

    assert subsets_any_sendable(server, m.ConnectionOpenOk)


def test_open_optional_errors() -> None:
    assert error_replies_to(opening(), m.ConnectionOpen) == connection_errors(
        mf.ReplyCode.INVALID_PATH, mf.ReplyCode.NOT_ALLOWED
    )


def test_open_error_closes_connection() -> None:
    server = opening()

    send_unwrap(server, m.ConnectionClose, reply_code=mf.ReplyCode.NOT_ALLOWED)

    assert not subsets_any_sendable(server, m.ConnectionOpenOk)

    receive_unwrap(server, m.ConnectionCloseOk())

    assert server.receive_protocol_header() is None


def test_start_ok_contradicts_start() -> None:
    server = greeted(NEGOTIATION_OPTIONS)
    start_ok = start_ok_of(send_unwrap(server, m.ConnectionStart))

    assert isinstance(
        server.receive(replace(start_ok, mechanism=d.ShortStr("whatever"))),
        Unrepresentable,
    )
    assert isinstance(
        server.receive(replace(start_ok, mechanism=d.ShortStr(""))), Unrepresentable
    )
    assert isinstance(
        server.receive(replace(start_ok, locale=d.ShortStr("fr_FR"))), Unrepresentable
    )


def test_tune_ok_contradicts_tune() -> None:
    server = tuning(NEGOTIATION_OPTIONS)
    tune_ok = tune_ok_of(send_unwrap(server, m.ConnectionTune))

    assert isinstance(
        server.receive(replace(tune_ok, channel_max=d.Short(8))), Unrepresentable
    )
    assert isinstance(
        server.receive(replace(tune_ok, frame_max=d.Long(0))), Unrepresentable
    )
    assert isinstance(
        server.receive(
            replace(tune_ok, frame_max=d.Long(constants.FRAME_MIN_FLOOR - 1))
        ),
        Unrepresentable,
    )


def test_tune_ok_negotiates() -> None:
    unlimited = Tunables(d.Short(0), d.Long(0), d.Short(0))
    server = tuning(replace(DEFAULT_NEGOTIATION_OPTIONS, tunables=unlimited))
    send_unwrap(server, m.ConnectionTune)

    receive_unwrap(server, m.ConnectionTuneOk(d.Short(7), d.Long(8192), d.Short(60)))
    receive_unwrap(server, m.ConnectionOpen())
    send_unwrap(server, m.ConnectionOpenOk)

    assert server.negotiated_tunables() == Tunables(
        d.Short(7), d.Long(8192), d.Short(60)
    )


def test_capabilities_not_offered() -> None:
    server = channelled(NEGOTIATION_OPTIONS)
    consume(server)
    deliver(server, delivery_tag=1)

    assert isinstance(server.receive(m.ConfirmSelect()), Unrepresentable)
    assert isinstance(
        server.receive(m.BasicNack(delivery_tag=d.LongLong(1))), Unrepresentable
    )


def test_capabilities_not_accepted() -> None:
    server = greeted()
    start = send_unwrap(server, m.ConnectionStart)
    receive_unwrap(server, replace(start_ok_of(start), client_properties=mf.Table()))
    receive_unwrap(server, tune_ok_of(send_unwrap(server, m.ConnectionTune)))
    receive_unwrap(server, m.ConnectionOpen())
    send_unwrap(server, m.ConnectionOpenOk)
    receive_unwrap(server, m.ChannelOpen())
    send_unwrap(server, m.ChannelOpenOk)
    receive_unwrap(server, m.ConfirmSelect())
    send_unwrap(server, m.ConfirmSelectOk)
    publish(server)

    assert not subsets_any_sendable(server, m.BasicNack)

    consume(server)
    deliver(server, delivery_tag=1)

    assert not subsets_any_sendable(server, m.BasicCancel)
    receive_unwrap(server, m.BasicNack(delivery_tag=d.LongLong(1)))
