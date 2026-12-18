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

from collections.abc import Iterator, Mapping

from amqp_imposter.control.client import (
    Transcript,
    amqp_table_values,
    format_method,
    pattern_matches,
    pb,
)
from amqp_imposter.model import method_fields as mf

from .prop_general import (
    PropertyViolation,
    Settlement,
    check_recovers_within,
    client_stop_index,
    event_and_method,
    is_channel_invalidated,
    tags_settled_by,
)
from .runner import ImposterCapture

MAX_HEADER_DEPTH = 32

type SettlementPattern = (
    pb.BasicAckPattern | pb.BasicNackPattern | pb.BasicRejectPattern
)


def amqp_value_depth(value: mf.TableValue) -> int:
    match value:
        case Mapping():
            return 1 + max(map(amqp_value_depth, value.values()), default=0)
        case tuple():
            return 1 + max(map(amqp_value_depth, value), default=0)
        case _:
            return 0


def amqp_table_nesting_depth(table: pb.AmqpTable) -> int:
    return max(map(amqp_value_depth, amqp_table_values(table).values()), default=0)


def expected_settlements(deliver: pb.BasicDeliver) -> tuple[SettlementPattern, ...]:
    if amqp_table_nesting_depth(deliver.properties.headers) > MAX_HEADER_DEPTH:
        return (pb.BasicRejectPattern(requeue=False),)
    else:
        return (
            pb.BasicAckPattern(),
            pb.BasicNackPattern(requeue=True),
            pb.BasicRejectPattern(requeue=True),
        )


def is_expected_settlement(deliver: pb.BasicDeliver, settlement: Settlement) -> bool:
    return any(
        pattern_matches(pattern, settlement)
        for pattern in expected_settlements(deliver)
    )


def list_delivery_settlements(
    transcript: Transcript,
) -> Iterator[tuple[pb.BasicDeliver, Settlement, pb.TranscriptLine]]:
    unsettled: dict[int, pb.BasicDeliver] = {}
    highest_settled_tag = 0

    for line in transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_EGRESS, pb.BasicDeliver() as deliver):
                unsettled[deliver.delivery_tag] = deliver
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.BasicAck() | pb.BasicNack() | pb.BasicReject() as settlement,
            ):
                settled = tags_settled_by(frozenset(unsettled), settlement)
                highest_settled_tag = max((highest_settled_tag, *settled))
                for tag in sorted(settled):
                    yield unsettled.pop(tag), settlement, line
            case (
                pb.TRANSCRIPT_EVENT_METHOD_INGRESS,
                pb.ChannelClose() | pb.ConnectionClose(),
            ):
                for tag in sorted(unsettled):
                    if tag <= highest_settled_tag:
                        requeue = pb.BasicReject(delivery_tag=tag, requeue=True)
                        yield unsettled[tag], requeue, line

        if is_channel_invalidated(line):
            unsettled = {}
            highest_settled_tag = 0


def list_delivery_ack_indices(transcript: Transcript) -> Iterator[int]:
    return (
        line.index
        for _, settlement, line in list_delivery_settlements(transcript)
        if isinstance(settlement, pb.BasicAck)
    )


def filter_delivery_indices_by_settlement(
    transcript: Transcript, settlement: Settlement
) -> Iterator[int]:
    for line in transcript:
        match event_and_method(line):
            case (
                pb.TRANSCRIPT_EVENT_METHOD_EGRESS,
                pb.BasicDeliver() as deliver,
            ) if is_expected_settlement(deliver, settlement):
                yield line.index


def check_expected_settlements(capture: ImposterCapture) -> PropertyViolation | None:
    for deliver, settlement, line in list_delivery_settlements(capture.transcript):
        if not is_expected_settlement(deliver, settlement):
            return PropertyViolation(
                f"Settled delivery_tag={deliver.delivery_tag} "
                f"as {format_method(settlement)!r}: "
                f"expected one of {list(map(format_method, expected_settlements(deliver)))}",
                line.index,
            )

    return None


def check_consumes(
    capture: ImposterCapture, queue: str, priority: int
) -> PropertyViolation | None:
    expected = (queue, False, pb.AmqpValue(long=priority))

    for line in capture.transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.BasicConsume() as consume) if (
                consume.queue,
                consume.no_ack,
                consume.arguments.entries.get("x-priority"),
            ) != expected:
                # TODO we could generalise this check if we expose more in perftest
                return PropertyViolation(
                    f"Consumed with {format_method(consume)!r}: "
                    f"expected queue={queue!r}, no_ack=false, x-priority={priority}",
                    line.index,
                )

    return None


def check_qos_before_consuming(
    capture: ImposterCapture, prefetch_count: int
) -> PropertyViolation | None:
    expected_qos = pb.BasicQos(prefetch_count=prefetch_count)
    prior_qos: pb.BasicQos | None = None

    for line in capture.transcript:
        match event_and_method(line):
            case (pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.ChannelOpen()):
                prior_qos = None
            case (pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.BasicQos() as qos):
                prior_qos = qos
            case (pb.TRANSCRIPT_EVENT_METHOD_INGRESS, pb.BasicConsume()) if (
                prior_qos != expected_qos
            ):
                return PropertyViolation(
                    f"Missed {format_method(expected_qos)!r} before consuming",
                    line.index,
                )

    return None


def check_delivery_count(
    capture: ImposterCapture, messages: int
) -> PropertyViolation | None:
    deliveries = len(
        tuple(filter_delivery_indices_by_settlement(capture.transcript, pb.BasicAck()))
    )

    if deliveries < messages:
        return PropertyViolation(
            f"Got {deliveries} deliveries expecting {format_method(pb.BasicAck())!r}: "
            f"expected >={messages}",
            None,
        )

    return None


def check_ack_count(
    capture: ImposterCapture, minimum: int, maximum: int
) -> PropertyViolation | None:
    ack_indices = tuple(list_delivery_ack_indices(capture.transcript))

    if len(ack_indices) < minimum:
        return PropertyViolation(
            f"Acked {len(ack_indices)} deliveries: expected >={minimum}", None
        )
    if len(ack_indices) > maximum:
        return PropertyViolation(
            f"Acked {len(ack_indices)} deliveries: expected <={maximum}",
            ack_indices[maximum],
        )

    return None


def check_consumer_recovers_within(
    capture: ImposterCapture, messages: int
) -> PropertyViolation | None:
    i_stop = client_stop_index(
        capture.transcript,
        filter_delivery_indices_by_settlement(capture.transcript, pb.BasicAck()),
        messages,
    )
    return check_recovers_within(capture.transcript, i_stop)
