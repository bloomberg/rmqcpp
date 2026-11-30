"""Copyright 2026 Bloomberg Finance L.P.
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
"""

from __future__ import annotations

from collections import defaultdict
from collections.abc import Callable, Iterable, Iterator, Sequence
from dataclasses import dataclass
from itertools import islice

import pytest
from amqp_imposter.control.client import (
    FORCED_REPLY_TEXT,
    ConcreteMethod,
    Transcript,
    format_method,
    format_transcript_around,
    pattern_matches,
    pb,
    transcript_line_method,
)
from amqp_imposter.control.client.transcript_util import (
    format_line_name,
)

from .runner import ImposterCapture


@dataclass(frozen=True, slots=True)
class PropertyViolation:
    reason: str
    i_line: int | None


type Property = Callable[[ImposterCapture], PropertyViolation | None]

type DeclarationPattern = pb.ExchangeDeclarePattern | pb.QueueDeclarePattern

type TopologyPattern = DeclarationPattern | pb.QueueBindPattern

type Settlement = pb.BasicAck | pb.BasicNack | pb.BasicReject


# N.b. the imposter supports one channel
# If that changes, change to track by channel number, e.g. return it here
def event_and_method(
    line: pb.TranscriptLine,
) -> tuple[pb.TranscriptEvent.ValueType, ConcreteMethod] | None:
    match transcript_line_method(line):
        case None:
            return None
        case method:
            return (line.event, method)


def matches_event_method(
    line: pb.TranscriptLine,
    event: pb.TranscriptEvent.ValueType,
    *methods: type[ConcreteMethod],
) -> bool:
    match event_and_method(line):
        case (line_event, method):
            return line_event == event and isinstance(method, methods)
        case None:
            return False


def is_channel_invalidated(line: pb.TranscriptLine) -> bool:
    return (
        line.event in (pb.TRANSCRIPT_EVENT_TCP_CONNECTED, pb.TRANSCRIPT_EVENT_TCP_DOWN)
        or matches_event_method(
            line,
            pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
            pb.ChannelOpen,
            pb.ChannelClose,
            pb.ConnectionClose,
        )
        or matches_event_method(
            line, pb.TRANSCRIPT_EVENT_METHOD_EGRESS, pb.ChannelClose, pb.ConnectionClose
        )
    )


def tags_settled_by(
    unsettled: frozenset[int], settlement: Settlement
) -> frozenset[int]:
    match settlement:
        case (
            pb.BasicAck(delivery_tag=delivery_tag, multiple=True)
            | pb.BasicNack(delivery_tag=delivery_tag, multiple=True)
        ):
            return frozenset(
                tag for tag in unsettled if delivery_tag == 0 or tag <= delivery_tag
            )
        case (
            pb.BasicAck(delivery_tag=delivery_tag)
            | pb.BasicNack(delivery_tag=delivery_tag)
            | pb.BasicReject(delivery_tag=delivery_tag)
        ):
            return unsettled & {delivery_tag}


def list_client_shutdowns(transcript: Transcript) -> Iterator[pb.TranscriptLine]:
    # track methods to be ignored as they are continuations of the shutdown sequence
    # so we shouldn't mistake them as having initiated it!
    to_ignore: frozenset[type[ConcreteMethod]] = frozenset()

    for line in transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_EGRESS, pb.BasicCancel()):
                to_ignore |= {pb.ChannelClose, pb.ConnectionClose}
            case (pb.TRANSCRIPT_EVENT_METHOD_EGRESS, pb.ChannelClose()):
                to_ignore |= {pb.ConnectionClose}
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.ChannelOpen() | pb.BasicConsume(),
            ):
                to_ignore = frozenset()
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.ChannelClose() | pb.ConnectionClose() as close,
            ) if type(close) in to_ignore:
                to_ignore -= {type(close)}
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.BasicCancel() | pb.ChannelClose() | pb.ConnectionClose(),
            ):
                yield line


def list_client_shutdown_indices(transcript: Transcript) -> Iterator[int]:
    return (line.index for line in list_client_shutdowns(transcript))


def first_client_shutdown_index(
    transcript: Transcript, *methods: type[ConcreteMethod]
) -> int | None:
    return next(
        (
            line.index
            for line in list_client_shutdowns(transcript)
            if matches_event_method(line, pb.TRANSCRIPT_EVENT_METHOD_INGRESS, *methods)
        ),
        None,
    )


def check_protocol_legal(capture: ImposterCapture) -> PropertyViolation | None:
    for line in capture.transcript:
        match line.event:
            case pb.TRANSCRIPT_EVENT_METHOD_UNREPRESENTABLE:
                return PropertyViolation(
                    f"Imposter reached unrepresentable server state: {format_line_name(line)}, {line.detail}",
                    line.index,
                )
            case pb.TRANSCRIPT_EVENT_TCP_REJECTED:
                return PropertyViolation(
                    f"Imposter rejected TCP connection: {line.detail}", line.index
                )
            case pb.TRANSCRIPT_EVENT_FRAME_MALFORMED:
                return PropertyViolation(f"Malformed frame: {line.detail}", line.index)

        match event_and_method(line):
            case (
                pb.TRANSCRIPT_EVENT_METHOD_EGRESS,
                pb.ConnectionClose() | pb.ChannelClose() as close,
            ) if close.reply_text == FORCED_REPLY_TEXT:
                return PropertyViolation(
                    f"Forced AMQP error: {format_line_name(line)}", line.index
                )

    return None


def check_declarations_before_work(
    capture: ImposterCapture, required: Sequence[TopologyPattern]
) -> PropertyViolation | None:
    declared: list[ConcreteMethod] = []

    for line in capture.transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.ChannelOpen()) | (
                pb.TRANSCRIPT_EVENT_METHOD_EGRESS,
                pb.BasicCancel(),
            ):
                declared = []
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.ExchangeDeclare() | pb.QueueDeclare() | pb.QueueBind() as declare,
            ):
                declared.append(declare)
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.BasicConsume() | pb.BasicPublish(),
            ) if missing := [
                pattern
                for pattern in required
                if not any(pattern_matches(pattern, method) for method in declared)
            ]:
                return PropertyViolation(
                    f"Missed declarations before {format_line_name(line)}: "
                    f"{list(map(format_method, missing))}",
                    line.index,
                )

    return None


def check_expected_declarations(
    capture: ImposterCapture, expected: Sequence[DeclarationPattern]
) -> PropertyViolation | None:
    for line in capture.transcript:
        match event_and_method(line):
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.ExchangeDeclare(passive=False)
                | pb.QueueDeclare(passive=False) as declare,
            ) if not any(pattern_matches(pattern, declare) for pattern in expected):
                return PropertyViolation(
                    f"Declared {format_method(declare)!r}: "
                    f"expected one of {list(map(format_method, expected))}",
                    line.index,
                )

    return None


def client_stop_index(
    transcript: Transcript, completion_indices: Iterable[int], messages: int
) -> int | None:
    final_completion = islice(completion_indices, messages - 1, messages)
    return min(
        (*final_completion, *list_client_shutdown_indices(transcript)), default=None
    )


def check_stays_stopped(capture: ImposterCapture) -> PropertyViolation | None:
    i_channel_stop = first_client_shutdown_index(
        capture.transcript, pb.BasicCancel, pb.ChannelClose, pb.ConnectionClose
    )
    i_connection_stop = first_client_shutdown_index(
        capture.transcript, pb.ConnectionClose
    )

    for line in capture.transcript:
        if line.event == pb.TRANSCRIPT_EVENT_TCP_CONNECTED:
            i_stop = i_connection_stop
        elif matches_event_method(
            line,
            pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
            pb.ChannelOpen,
            pb.BasicConsume,
            pb.ConfirmSelect,
            pb.BasicPublish,
        ):
            i_stop = i_channel_stop
        else:
            continue

        if i_stop is not None and line.index > i_stop:
            return PropertyViolation(
                f"{format_line_name(line)} after client shutdown at index {i_stop}",
                line.index,
            )

    return None


def check_recovers_within(
    transcript: Transcript, i_stop: int | None, max_secs: float = 120
) -> PropertyViolation | None:
    teardown_line: pb.TranscriptLine | None = None

    for line in transcript:
        if i_stop is not None and line.index > i_stop:
            return None
        if line.event == pb.TRANSCRIPT_EVENT_TCP_DOWN or matches_event_method(
            line,
            pb.TRANSCRIPT_EVENT_METHOD_EGRESS,
            pb.BasicCancel,
            pb.ChannelClose,
            pb.ConnectionClose,
        ):
            teardown_line = line
        elif teardown_line is not None and matches_event_method(
            line, pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.BasicConsume, pb.BasicPublish
        ):
            secs = (line.micros - teardown_line.micros) / 1_000_000
            if secs > max_secs:
                return PropertyViolation(
                    f"Resumed {secs:.1f} sec after {format_line_name(teardown_line)}: "
                    f"expected <={max_secs:.1f} sec",
                    line.index,
                )
            teardown_line = None

    if teardown_line is not None:
        return PropertyViolation(
            f"Never resumed after {format_line_name(teardown_line)}",
            teardown_line.index,
        )
    return None


def check_connections_closed(capture: ImposterCapture) -> PropertyViolation | None:
    i_openok: int | None = None

    for line in capture.transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_EGRESS, pb.ConnectionOpenOk()):
                i_openok = line.index
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS | pb.TRANSCRIPT_EVENT_METHOD_EGRESS,
                pb.ConnectionClose(),
            ):
                i_openok = None
            case _ if (
                line.event == pb.TRANSCRIPT_EVENT_TCP_DOWN and i_openok is not None
            ):
                # imposter exited gracefully, if we don't have a close then we've leaked the connection
                break

    if i_openok is not None:
        return PropertyViolation(
            f"Connection leaked or hung: open_ok at index {i_openok} was never closed",
            i_openok,
        )
    return None


def check_open_backoff(
    capture: ImposterCapture,
    window_opens: int = 10,
    min_window_secs: float = 5,  # N opens should be spread over at least T seconds
) -> PropertyViolation | None:
    for open_kind in (pb.ConnectionOpen, pb.ChannelOpen):
        opens = [
            line
            for line in capture.transcript
            if matches_event_method(line, pb.TRANSCRIPT_EVENT_METHOD_INGRESS, open_kind)
        ]

        for window_start, window_end in zip(opens, opens[window_opens:], strict=False):
            window_secs = (window_end.micros - window_start.micros) / 1_000_000
            if window_secs < min_window_secs:
                return PropertyViolation(
                    f">{window_opens} of {format_line_name(window_end)} in {window_secs:.1f} sec: "
                    f"expected >={min_window_secs:.1f} sec",
                    window_end.index,
                )

    return None


def check_clean_exit(capture: ImposterCapture) -> PropertyViolation | None:
    match capture.rc:
        case 0:
            return None
        case None:
            return PropertyViolation("Client did not exit in time", None)
        case rc:
            return PropertyViolation(f"Client exited ungracefully: rc={rc}", None)


def assert_properties(capture: ImposterCapture, properties: Iterable[Property]) -> None:
    # embed the clean exit check
    results = (
        check_clean_exit(capture),
        *(prop(capture) for prop in properties),
    )

    reasons_by_line: defaultdict[int | None, list[str]] = defaultdict(list)
    for failure in filter(None, results):
        reasons_by_line[failure.i_line].append(failure.reason)

    if reasons_by_line:
        pytest.fail(
            "\n\n".join(
                "\n".join(
                    (*reasons, format_transcript_around(capture.transcript, i_line))
                )
                for i_line, reasons in reasons_by_line.items()
            ),
            pytrace=False,
        )
