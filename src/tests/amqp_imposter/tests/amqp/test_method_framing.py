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

import struct
from dataclasses import fields, is_dataclass, replace
from typing import Any, get_args, get_origin, get_type_hints

import pika.frame as pf
import pika.spec as ps
import pytest
from pika.compat import long

from amqp_imposter.amqp import method_framing as fr
from amqp_imposter.model import domains as d
from amqp_imposter.model import method_fields as mf
from amqp_imposter.model import methods as m
from tests.amqp.helpers import CONNECTION_START, MAX_BUFFER

from ..helpers import concrete

SEED = 7
SAMPLES = 300
FRAME_MAX = 131072
FRAME_MIN = 4096

B_HEARTBEAT = b"\x08\x00\x00\x00\x00\x00\x00\xce"

ACK = fr.MethodOnChannel(1, m.BasicAck(delivery_tag=d.LongLong(1), multiple=False))
B_ACK = b"\x01\x00\x01\x00\x00\x00\r\x00<\x00P\x00\x00\x00\x00\x00\x00\x00\x01\x00\xce"

PUBLISH = fr.MethodOnChannel(
    1,
    m.BasicPublish(
        exchange=d.ShortStr("ex"),
        routing_key=d.ShortStr("rk"),
        mandatory=False,
        immediate=False,
        properties=mf.MessageProperties(
            content_type=d.ShortStr("text/plain"), delivery_mode=d.Octet(2)
        ),
        body=b"hello",
    ),
)
B_PUBLISH = (
    b"\x01\x00\x01\x00\x00\x00\r\x00<\x00(\x00\x00\x02ex\x02rk\x00\xce"
    b"\x02\x00\x01\x00\x00\x00\x1a\x00<\x00\x00\x00\x00\x00\x00\x00\x00\x00\x05\x90\x00\ntext/plain\x02\xce"
    b"\x03\x00\x01\x00\x00\x00\x05hello\xce"
)


def test_decode_protocol_header() -> None:
    assert fr.decode_one(fr.PROTOCOL_HEADER_091, FRAME_MAX, MAX_BUFFER) == (
        fr.ProtocolHeader(fr.PROTOCOL_HEADER_091),
        len(fr.PROTOCOL_HEADER_091),
    )


def test_heartbeat_compose_decode_encode() -> None:
    assert fr.encode(fr.Heartbeat(), FRAME_MAX) == B_HEARTBEAT
    assert fr.decode_one(B_HEARTBEAT, FRAME_MAX, MAX_BUFFER) == (
        fr.Heartbeat(),
        len(B_HEARTBEAT),
    )


@pytest.mark.parametrize(
    ("egress", "encoded"),
    (
        (ACK, B_ACK),
        (PUBLISH, B_PUBLISH),
    ),
    ids=("ack", "publish"),
)
def test_encodings(egress: fr.MethodOnChannel, encoded: bytes) -> None:
    assert fr.encode(egress, FRAME_MAX) == encoded
    assert fr.decode_one(encoded, FRAME_MAX, MAX_BUFFER) == (egress, len(encoded))


# fmt: off
@pytest.mark.parametrize(
    "egress",
    (
        fr.MethodOnChannel(1, m.BasicAck(delivery_tag=d.LongLong(7), multiple=True)),
        fr.MethodOnChannel(1, m.ChannelOpenOk()),
        fr.MethodOnChannel(0, m.ConnectionStart(version_major=d.Octet(0), version_minor=d.Octet(9), server_properties=mf.Table({d.ShortStr("capabilities"): mf.Table({d.ShortStr("basic.nack"): True})}), mechanisms=("PLAIN", "AMQPLAIN"), locales=("en_US",))),
        fr.MethodOnChannel(1, m.QueueDeclare(queue=d.ShortStr("q"), passive=False, durable=True, exclusive=False, auto_delete=False, no_wait=False, arguments=mf.Table({d.ShortStr("x-max-length"): d.SignedLongLong(10)}))),
        fr.MethodOnChannel(1, m.BasicDeliver(consumer_tag=d.ShortStr("ct"), delivery_tag=d.LongLong(1), redelivered=False, exchange=d.ShortStr("ex"), routing_key=d.ShortStr("rk"), properties=mf.MessageProperties(content_type=d.ShortStr("text/plain")), body=b"hi")),
    ),
)
def test_compose_decode_encode(egress: fr.MethodOnChannel) -> None:
    encoded = fr.encode(egress, FRAME_MAX)
    assert fr.decode_one(encoded, FRAME_MAX, MAX_BUFFER) == (egress, len(encoded))

# fmt: on


def test_decode_in_increments() -> None:
    other = fr.MethodOnChannel(
        1, m.BasicAck(delivery_tag=d.LongLong(2), multiple=False)
    )
    buffer = fr.encode(ACK, FRAME_MAX) + fr.encode(other, FRAME_MAX)

    assert list(fr.decode_many(buffer, lambda: FRAME_MAX, MAX_BUFFER)) == [
        (ACK, fr.encode(other, FRAME_MAX)),
        (other, b""),
    ]

    seen_items: list[fr.Ingress] = []
    carry = b""
    for byte in buffer:
        carry += bytes([byte])
        for item, rest in fr.decode_many(carry, lambda: FRAME_MAX, MAX_BUFFER):
            carry = rest
            seen_items.append(item)

    assert seen_items == [ACK, other]


def test_frame_remainder() -> None:
    encoded = fr.encode(PUBLISH, FRAME_MAX)
    i_cut = len(encoded) - 3

    assert fr.decode_one(encoded[:i_cut], FRAME_MAX, MAX_BUFFER)[0] is None
    assert fr.decode_one(encoded, FRAME_MAX, MAX_BUFFER) == (PUBLISH, len(encoded))


def test_frame_body_remainder() -> None:
    big = fr.MethodOnChannel(
        1,
        m.BasicDeliver(
            consumer_tag=d.ShortStr("c"),
            delivery_tag=d.LongLong(1),
            redelivered=False,
            exchange=d.ShortStr("e"),
            routing_key=d.ShortStr("r"),
            properties=mf.MessageProperties(),
            body=b"x" * 5000,
        ),
    )
    split = fr.encode(big, FRAME_MIN)
    unsplit = fr.encode(big, 0)

    assert fr.decode_one(split, FRAME_MAX, MAX_BUFFER) == (big, len(split))
    assert fr.decode_one(unsplit, 0, MAX_BUFFER) == (big, len(unsplit))


@pytest.mark.parametrize(
    "bad",
    (
        pytest.param(B_ACK[:-1] + b"\x00", id="bad_frame_end"),
        pytest.param(b"\x63\x00\x01\x00\x00\x00\x01\x00\xce", id="bad_frame_type"),
        pytest.param(
            b"\x01\x00\x01\x00\x00\x00\x04\x00\x3c\x03\xe7\xce",
            id="unknown_method",
        ),
        pytest.param(
            B_PUBLISH.replace(b"text/plain\x02\xce", b"text/plain\x02\x00"),
            id="bad_header_frame_end",
        ),
        pytest.param(
            pf.Method(1, ps.Queue.Declare(arguments={"h": long(0)}))
            .marshal()
            .replace(b"\x01hl" + bytes(8), b"\x01hd" + struct.pack(">d", 1e300)),
            id="unrepresentable_table_value",
        ),
    ),
)
def test_bad_frames(bad: bytes) -> None:
    assert isinstance(fr.decode_one(bad, FRAME_MAX, MAX_BUFFER)[0], fr.Undecodable)


def test_frame_max() -> None:
    assert fr.decode_one(B_ACK, len(B_ACK), MAX_BUFFER) == (ACK, len(B_ACK))
    assert isinstance(
        fr.decode_one(B_ACK, len(B_ACK) - 1, MAX_BUFFER)[0], fr.Undecodable
    )
    assert isinstance(
        fr.decode_one(B_ACK[: ps.FRAME_HEADER_SIZE], len(B_ACK) - 1, MAX_BUFFER)[0],
        fr.Undecodable,
    )
    assert isinstance(
        fr.decode_one(B_PUBLISH, len(B_ACK), MAX_BUFFER)[0], fr.Undecodable
    )


def test_buffer_maxed() -> None:
    huge = b"\x01\x00\x01" + (10_000_000).to_bytes(4, "big") + b"\x00" * 200

    assert isinstance(fr.decode_one(huge, 0, 100)[0], fr.Undecodable)


EMPTY_ON_THE_WIRE: dict[str, Any] = {
    "arguments": mf.Table(),
    "properties": mf.MessageProperties(),
}


def as_received(method: m.Method) -> m.Method:
    return m.set_fields(
        method,
        {
            name: EMPTY_ON_THE_WIRE[name]
            if value is None and name in EMPTY_ON_THE_WIRE
            else value
            for name, value in m.get_fields(method).items()
        },
    )


def has_field_domains(value: Any) -> bool:
    hints = get_type_hints(type(value))

    return all(
        isinstance(
            getattr(value, one.name),
            tuple(
                get_origin(t) or t
                for t in get_args(hints[one.name]) or (hints[one.name],)
            ),
        )
        and (
            not is_dataclass(getattr(value, one.name))
            or has_field_domains(getattr(value, one.name))
        )
        for one in fields(value)
    )


@pytest.mark.parametrize("kind", m.METHOD_KINDS, ids=lambda k: k.__name__)
def test_every_kind_compose_decode_encode(kind: type[m.Method]) -> None:
    egress = fr.MethodOnChannel(1, concrete(kind, SEED))
    received = fr.MethodOnChannel(egress.channel, as_received(egress.method))
    encoded = fr.encode(egress, FRAME_MAX)
    decoded, len_consumed = fr.decode_one(encoded, FRAME_MAX, MAX_BUFFER)

    assert (decoded, len_consumed) == (received, len(encoded))
    assert isinstance(decoded, fr.MethodOnChannel)
    assert has_field_domains(decoded.method)


@pytest.mark.parametrize(
    "kind", (m.BasicDeliver, m.BasicGetOk), ids=lambda k: k.__name__
)
def test_generated_content_fits_min_frame(kind: type[m.Method]) -> None:
    for seed in range(SAMPLES):
        egress = fr.MethodOnChannel(1, concrete(kind, seed))
        received = fr.MethodOnChannel(egress.channel, as_received(egress.method))
        encoded = fr.encode(egress, FRAME_MIN)

        assert fr.decode_one(encoded, FRAME_MIN, MAX_BUFFER) == (received, len(encoded))


def test_absent_longstr_is_empty() -> None:
    assert fr.from_pika(ps.Connection.StartOk()) == m.ConnectionStartOk(
        client_properties=mf.Table(),
        mechanism=d.ShortStr("PLAIN"),
        locale=d.ShortStr("en_US"),
        response="",
    )


def test_absent_delimited_longstr_is_empty() -> None:
    spec = ps.Connection.Start()
    spec.mechanisms, spec.locales = "", ""

    assert fr.from_pika(spec) == replace(
        CONNECTION_START, server_properties=mf.Table(), mechanisms=(), locales=()
    )
