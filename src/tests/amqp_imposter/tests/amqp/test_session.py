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

import pytest

from amqp_imposter.amqp import method_framing as fr
from amqp_imposter.amqp import session as se
from amqp_imposter.amqp.transcript import TranscriptEvent as ev
from amqp_imposter.model import constants as c
from amqp_imposter.model import domains as d
from amqp_imposter.model import methods as m
from amqp_imposter.model.method_scripts import Received, ScriptRule
from amqp_imposter.model.method_weights import WeightedSelector

from .helpers import (
    B_BAD_FRAME,
    B_OVERLONG_FRAME,
    BASIC_CONSUME,
    BASIC_PUBLISH,
    CHANNEL,
    CHANNEL_CLOSE,
    CONNECTION_CLOSE,
    CONNECTION_START,
    CONNECTION_START_OK,
    CONNECTION_TUNE_OK,
    FRAME_MAX,
    GLOBAL_CHANNEL,
    MAX_BUFFER,
    OTHER_CHANNEL,
    SCRIPTED_REPLIES,
    SEED,
    STOP_WEIGHT_DRAIN,
    STOP_WEIGHT_LIKELY,
    connection_open_handshake,
    encoded_method,
    filter_action_method_kinds,
    filter_action_methods,
    has_socket_close_action,
    session_connected,
    transcript_events,
    transcript_method_lines,
    transcript_time_normalised,
)

IDLES = 20
MANY_IDLES = 200


def test_session_starts() -> None:
    session = se.Session(se.SessionConfig(seed=SEED, stop_weight=STOP_WEIGHT_DRAIN))

    assert transcript_events(session.transcript_lines()) == (ev.SESSION_STARTED,)
    assert session.transcript_lines()[0].index == 0


def test_connect_then_disconnect() -> None:
    session = se.Session(se.SessionConfig(seed=SEED, stop_weight=STOP_WEIGHT_DRAIN))

    assert session.on_connected() == ()
    assert session.on_disconnected() == ()
    assert transcript_events(session.transcript_lines()) == (
        ev.SESSION_STARTED,
        ev.TCP_CONNECTED,
        ev.TCP_DOWN,
    )


def test_rejected() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)

    acts = session.on_rejected()

    assert has_socket_close_action(acts)
    assert transcript_events(session.transcript_lines())[-1] == ev.TCP_REJECTED


def test_ingress_protocol_header() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)

    acts = session.on_ingress(fr.PROTOCOL_HEADER_091)

    assert filter_action_methods(acts) == (
        fr.MethodOnChannel(GLOBAL_CHANNEL, CONNECTION_START),
    )
    assert transcript_events(session.transcript_lines())[-2:] == (
        ev.PROTOCOL_HEADER,
        ev.METHOD_EGRESS,
    )


def test_connection_open_handshake() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)

    acts = connection_open_handshake(session)

    assert filter_action_method_kinds(acts) == [
        m.ConnectionStart,
        m.ConnectionTune,
        m.ConnectionOpenOk,
    ]
    assert ev.METHOD_INGRESS in transcript_events(session.transcript_lines())


def test_method_before_protocol_header() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)

    acts = session.on_ingress(encoded_method(CONNECTION_START_OK))

    assert has_socket_close_action(acts)
    assert (
        transcript_events(session.transcript_lines())[-1] == ev.METHOD_UNREPRESENTABLE
    )


def test_second_protocol_header() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    acts = session.on_ingress(fr.PROTOCOL_HEADER_091)

    assert has_socket_close_action(acts)
    assert (
        transcript_events(session.transcript_lines())[-1] == ev.METHOD_UNREPRESENTABLE
    )


def test_unsupported_protocol_header() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    amqp_0_10 = b"AMQP\x01\x01\x00\x0a"

    acts = session.on_ingress(amqp_0_10)

    assert acts == (
        se.SocketWrite(fr.PROTOCOL_HEADER_091),
        se.SocketClose(se.REASON_UNSUPPORTED_PROTOCOL),
    )
    assert session.transcript_lines()[-1].event == ev.METHOD_UNREPRESENTABLE
    assert session.transcript_lines()[-1].wire_bytes == amqp_0_10


def test_malformed_frame() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    acts = session.on_ingress(B_BAD_FRAME)

    assert has_socket_close_action(acts)
    assert transcript_events(session.transcript_lines())[-1] == ev.FRAME_MALFORMED


@pytest.mark.parametrize(
    ("method", "channel"),
    (
        (CONNECTION_START_OK, CHANNEL),
        (m.ChannelOpen(), GLOBAL_CHANNEL),
    ),
    ids=("connection_not_on_global", "channel_on_global"),
)
def test_bad_channels(method: m.Method, channel: int) -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    assert has_socket_close_action(session.on_ingress(encoded_method(method, channel)))


def test_two_channels_at_once() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    acts = session.on_ingress(encoded_method(m.ChannelOpen(), OTHER_CHANNEL))

    assert has_socket_close_action(acts)


def test_wrong_channel() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    acts = session.on_ingress(encoded_method(BASIC_PUBLISH, OTHER_CHANNEL))

    assert has_socket_close_action(acts)


def test_channel_max() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)
    session.on_ingress(encoded_method(CONNECTION_START_OK))
    session.on_ingress(
        encoded_method(replace(CONNECTION_TUNE_OK, channel_max=d.Short(CHANNEL)))
    )
    session.on_ingress(encoded_method(m.ConnectionOpen()))

    ok = session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))
    session.on_ingress(encoded_method(CHANNEL_CLOSE, CHANNEL))
    too_high = session.on_ingress(encoded_method(m.ChannelOpen(), OTHER_CHANNEL))

    assert not has_socket_close_action(ok)
    assert has_socket_close_action(too_high)


def test_frame_max() -> None:
    frame_max = c.FRAME_MIN_FLOOR
    session = session_connected(
        STOP_WEIGHT_DRAIN,
        (
            *SCRIPTED_REPLIES,
            ScriptRule(Received(m.BasicPublish()), then_send=m.BasicReturn()),
        ),
    )
    publish = fr.MethodOnChannel(
        CHANNEL, replace(BASIC_PUBLISH, mandatory=True, body=bytes(2 * frame_max))
    )

    acts = session.on_ingress(
        fr.PROTOCOL_HEADER_091
        + encoded_method(CONNECTION_START_OK)
        + encoded_method(replace(CONNECTION_TUNE_OK, frame_max=d.Long(frame_max)))
        + encoded_method(m.ConnectionOpen())
        + encoded_method(m.ChannelOpen(), CHANNEL)
        + fr.encode(publish, frame_max)
        + fr.encode(publish, FRAME_MAX)
    )
    payload = b"".join(act.payload for act in acts if isinstance(act, se.SocketWrite))

    assert m.BasicReturn in [
        type(item.method)
        for item, _ in fr.decode_many(payload, lambda: frame_max, MAX_BUFFER)
        if isinstance(item, fr.MethodOnChannel)
    ]
    assert has_socket_close_action(acts)


def test_frame_max_during_close() -> None:
    frame_max = c.FRAME_MIN_FLOOR
    session = session_connected(
        STOP_WEIGHT_DRAIN,
        (
            ScriptRule(
                Received(m.ConnectionClose()),
                then_send=m.BasicDeliver(body=bytes(3 * frame_max)),
            ),
            *SCRIPTED_REPLIES,
        ),
    )
    session.on_ingress(fr.PROTOCOL_HEADER_091)
    session.on_ingress(encoded_method(CONNECTION_START_OK))
    session.on_ingress(
        encoded_method(replace(CONNECTION_TUNE_OK, frame_max=d.Long(frame_max)))
    )
    session.on_ingress(encoded_method(m.ConnectionOpen()))
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))
    session.on_ingress(encoded_method(replace(BASIC_CONSUME, no_wait=True), CHANNEL))

    acts = session.on_ingress(encoded_method(CONNECTION_CLOSE))
    payload = b"".join(act.payload for act in acts if isinstance(act, se.SocketWrite))
    assert [
        type(item.method)
        for item, _ in fr.decode_many(payload, lambda: frame_max, MAX_BUFFER)
        if isinstance(item, fr.MethodOnChannel)
    ] == [m.BasicDeliver, m.ConnectionCloseOk]


def test_duplicate_open() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    acts = session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    assert not has_socket_close_action(acts)
    assert filter_action_method_kinds(acts) == [m.ConnectionClose]


def test_channel_close() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))
    session.on_ingress(encoded_method(CHANNEL_CLOSE, CHANNEL))

    acts = session.on_ingress(encoded_method(m.ChannelOpen(), OTHER_CHANNEL))

    assert not has_socket_close_action(acts)
    assert filter_action_methods(acts) == (
        fr.MethodOnChannel(OTHER_CHANNEL, m.ChannelOpenOk()),
    )


def test_simultaneous_channel_close() -> None:
    session = session_connected(
        STOP_WEIGHT_DRAIN,
        script=(
            ScriptRule(Received(m.BasicPublish()), then_send=m.ChannelClose()),
            *SCRIPTED_REPLIES,
        ),
    )
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    closing = session.on_ingress(encoded_method(BASIC_PUBLISH, CHANNEL))
    closing += session.on_ingress(encoded_method(CHANNEL_CLOSE, CHANNEL))
    reopening = session.on_ingress(encoded_method(m.ChannelCloseOk(), CHANNEL))
    reopening += session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    assert filter_action_method_kinds(closing) == [m.ChannelClose, m.ChannelCloseOk]
    assert not has_socket_close_action(reopening)
    assert filter_action_methods(reopening) == (
        fr.MethodOnChannel(CHANNEL, m.ChannelOpenOk()),
    )


def test_simultaneous_connection_close() -> None:
    session = session_connected(
        STOP_WEIGHT_DRAIN,
        script=(
            ScriptRule(Received(m.BasicPublish()), then_send=m.ConnectionClose()),
            *SCRIPTED_REPLIES,
        ),
    )
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))

    closing = session.on_ingress(encoded_method(BASIC_PUBLISH, CHANNEL))
    closing += session.on_ingress(encoded_method(CONNECTION_CLOSE))
    completing = session.on_ingress(encoded_method(m.ConnectionCloseOk()))

    assert filter_action_method_kinds(closing) == [
        m.ConnectionClose,
        m.ConnectionCloseOk,
    ]
    assert not has_socket_close_action(closing)
    assert has_socket_close_action(completing)


def test_reconnect_clean_slate() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)
    session.on_ingress(encoded_method(CONNECTION_START_OK))
    session.on_disconnected()

    session.on_connected()
    acts = session.on_ingress(fr.PROTOCOL_HEADER_091)

    assert not has_socket_close_action(acts)
    assert filter_action_method_kinds(acts) == [m.ConnectionStart]


def test_reconnect_then_redeliver() -> None:
    session = session_connected(
        STOP_WEIGHT_DRAIN,
        script=(
            *SCRIPTED_REPLIES,
            ScriptRule(Received(m.BasicGet()), then_send=m.BasicGetOk(body=b"unacked")),
        ),
    )
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))
    session.on_ingress(
        encoded_method(m.BasicGet(queue=d.ShortStr("q"), no_ack=False), CHANNEL)
    )
    session.on_disconnected()

    session.on_connected()
    connection_open_handshake(session)
    session.on_ingress(encoded_method(m.ChannelOpen(), CHANNEL))
    acts = session.on_ingress(encoded_method(BASIC_CONSUME, CHANNEL))

    assert any(
        isinstance(sent.method, m.BasicDeliver)
        and sent.method.redelivered is True
        and sent.method.body == b"unacked"
        for sent in filter_action_methods(acts)
    )


def test_nothing_to_send() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)

    i = len(session.transcript_lines())
    acts: tuple[se.SocketAction, ...] = ()

    acts += session.on_idle()
    acts += session.on_idle()
    acts += session.on_idle()
    acts += session.on_idle()

    assert filter_action_methods(acts) == ()
    assert session.transcript_lines()[i:] == ()  # no-op timeouts only


def test_zero_weight_never_sent() -> None:
    session = se.Session(
        se.SessionConfig(seed=SEED, weights=(WeightedSelector(m.ConnectionStart(), 0),))
    )
    session.on_connected()

    acts = session.on_ingress(fr.PROTOCOL_HEADER_091)
    acts += session.on_idle()
    acts += session.on_idle()
    acts += session.on_idle()

    assert filter_action_methods(acts) == ()


def test_idle_weights_iff_idle() -> None:
    session = se.Session(
        se.SessionConfig(
            seed=SEED,
            stop_weight=STOP_WEIGHT_DRAIN,
            weights=(WeightedSelector(m.ConnectionStart(), 0),),
            idle_weights=(WeightedSelector(m.ConnectionStart()),),
        )
    )
    session.on_connected()

    assert filter_action_methods(session.on_ingress(fr.PROTOCOL_HEADER_091)) == ()

    idle_acts = tuple(act for _ in range(IDLES) for act in session.on_idle())

    assert filter_action_method_kinds(idle_acts) == [m.ConnectionStart]


def test_script_method_on_receive() -> None:
    session = se.Session(
        se.SessionConfig(
            seed=SEED,
            stop_weight=STOP_WEIGHT_DRAIN,
            weights=(WeightedSelector(m.ConnectionTune(), 0),),
            script=(
                ScriptRule(
                    Received(m.ConnectionStartOk()), then_send=m.ConnectionTune()
                ),
            ),
        )
    )
    session.on_connected()
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    acts = session.on_ingress(encoded_method(CONNECTION_START_OK))

    assert filter_action_method_kinds(acts) == [m.ConnectionTune]


def test_deterministic() -> None:
    first, second = (
        session_connected(STOP_WEIGHT_DRAIN),
        session_connected(STOP_WEIGHT_DRAIN),
    )

    connection_open_handshake(first)
    connection_open_handshake(second)

    assert transcript_time_normalised(
        first.transcript_lines()
    ) == transcript_time_normalised(second.transcript_lines())


def test_reset_seed() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    before = transcript_time_normalised(session.transcript_lines())

    session.reset()
    session.on_connected()
    connection_open_handshake(session)

    assert transcript_time_normalised(session.transcript_lines()) == before


def test_reset_transcript() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)

    session.reset()

    assert transcript_events(session.transcript_lines()) == (ev.SESSION_STARTED,)


def test_reset_config() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    replacement = se.SessionConfig(seed=99, idle_millis=7)

    session.reset(replacement)

    assert session.config == replacement


def test_transcript_time_order() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    lines = session.transcript_lines()

    assert [line.index for line in lines] == list(range(len(lines)))
    assert [line.micros for line in lines] == sorted(line.micros for line in lines)


def test_greeting() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    assert session.is_greeted() is False

    session.on_ingress(fr.PROTOCOL_HEADER_091)
    assert session.is_greeted() is True

    session.on_disconnected()
    assert session.is_greeted() is False


def test_reset_greeting() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    session.reset()

    assert session.is_greeted() is False


def test_reset_not_total_ingress_count() -> None:
    session = session_connected(STOP_WEIGHT_DRAIN)
    connection_open_handshake(session)
    before = session.total_ingress_methods
    assert before > 0

    session.reset()

    assert session.total_ingress_methods == before


def test_ingress_buffer_maxed() -> None:
    session = se.Session(
        se.SessionConfig(seed=SEED, stop_weight=STOP_WEIGHT_DRAIN, max_buffer=100)
    )
    session.on_connected()
    session.on_ingress(fr.PROTOCOL_HEADER_091)

    acts = session.on_ingress(B_OVERLONG_FRAME)

    assert has_socket_close_action(acts)
    assert transcript_events(session.transcript_lines())[-1] == ev.FRAME_MALFORMED


def test_transcript_capped() -> None:
    session = se.Session(
        se.SessionConfig(
            seed=SEED, stop_weight=STOP_WEIGHT_DRAIN, max_transcript_lines=2
        )
    )
    session.on_connected()
    session.on_disconnected()

    lines = session.transcript_lines()

    assert len(lines) == 2
    assert lines[0].index == 1


def test_transcribe_consumer() -> None:
    session = session_connected(STOP_WEIGHT_LIKELY)

    for setup_part in (
        fr.PROTOCOL_HEADER_091,
        encoded_method(CONNECTION_START_OK),
        encoded_method(CONNECTION_TUNE_OK),
        encoded_method(m.ConnectionOpen()),
        encoded_method(m.ChannelOpen(), CHANNEL),
        encoded_method(BASIC_CONSUME, CHANNEL),
    ):
        i = len(session.transcript_lines())
        session.on_ingress(setup_part)
        for _ in range(IDLES):
            session.on_idle()
        assert all(
            line.event in (ev.METHOD_INGRESS, ev.METHOD_EGRESS)
            for line in transcript_method_lines(session.transcript_lines()[i:])
        )

    i = len(session.transcript_lines())
    for _ in range(MANY_IDLES):
        session.on_idle()

    lines = session.transcript_lines()[i:]  # cut the transcript to the idle part
    assert lines[0].event == ev.IDLE_TIMEOUT

    method_lines = transcript_method_lines(lines)
    assert method_lines
    assert all(line.event == ev.METHOD_EGRESS for line in method_lines)
