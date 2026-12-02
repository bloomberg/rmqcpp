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

from amqp_imposter.model import (
    DEFAULT_NEGOTIATION_OPTIONS,
    ModelServer,
)
from amqp_imposter.model import domains as d
from amqp_imposter.model import method_fields as mf
from amqp_imposter.model import methods as m

from ..helpers import (
    CONSUMER_TAG,
    DO_CANCEL,
    DO_CHANNEL_CLOSE,
    DO_CONNECTION_CLOSE,
    EXCHANGE,
    OTHER_QUEUE,
    QUEUE,
    QUEUE_ARGUMENTS,
    DoTeardown,
    channel_errors,
    channelled,
    consume,
    error_replies_to,
    get,
    lookup_sendables,
    lookup_unique_sendable,
    receive_unwrap,
    reconnect,
    reopen_channel,
    send_unwrap,
    subsets_any_sendable,
)


def declare_exclusive(server: ModelServer) -> None:
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))
    send_unwrap(server, m.QueueDeclareOk)


@pytest.mark.xfail(
    strict=True,
    reason="counts are not yet derived for exclusive declarations",
)
def test_declare_new_exclusive_counts_zero() -> None:
    server = channelled()

    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))
    declare_ok = lookup_unique_sendable(server, m.QueueDeclareOk)

    # only our own queue can satisfy an exclusive declare, and we haven't declared one yet
    assert (declare_ok.message_count, declare_ok.consumer_count) == (0, 0)


def test_declare_new_exclusive_errors() -> None:
    server = channelled()

    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))

    assert channel_errors(
        mf.ReplyCode.RESOURCE_LOCKED, mf.ReplyCode.PRECONDITION_FAILED
    ) <= error_replies_to(server, m.QueueDeclare)


def test_redeclare_exclusive_message_count_is_arbitrary() -> None:
    server = channelled()

    declare_exclusive(server)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))

    assert lookup_unique_sendable(server, m.QueueDeclareOk).message_count == mf.GEN_LONG


@pytest.mark.parametrize(
    "redeclare",
    (
        m.QueueDeclare(queue=QUEUE, exclusive=True, durable=True),
        m.QueueDeclare(queue=QUEUE, exclusive=True, arguments=QUEUE_ARGUMENTS),
        m.QueueDeclare(queue=QUEUE, exclusive=True, auto_delete=True),
        m.QueueDeclare(queue=QUEUE),
    ),
    ids=("durable", "arguments", "auto_delete", "exclusive"),
)
def test_redeclare_exclusive_mismatch(redeclare: m.QueueDeclare) -> None:
    server = channelled()

    declare_exclusive(server)
    receive_unwrap(server, redeclare)

    # it may have been deleted and is then declared afresh
    assert subsets_any_sendable(server, m.QueueDeclareOk)
    assert channel_errors(
        mf.ReplyCode.PRECONDITION_FAILED, mf.ReplyCode.RESOURCE_LOCKED
    ) <= error_replies_to(server, m.QueueDeclare)


@pytest.mark.parametrize(
    "method",
    (
        m.QueueDeclare(queue=QUEUE, passive=True),
        m.QueueBind(queue=QUEUE, exchange=EXCHANGE),
        m.BasicConsume(queue=QUEUE, consumer_tag=CONSUMER_TAG),
        m.BasicGet(queue=QUEUE),
    ),
    ids=lambda method: type(method).__name__,
)
def test_use_exclusive_errors(method: m.Method) -> None:
    server = channelled()

    declare_exclusive(server)
    receive_unwrap(server, method)

    # it may have been deleted, and the name taken by another connection
    assert channel_errors(
        mf.ReplyCode.NOT_FOUND, mf.ReplyCode.RESOURCE_LOCKED
    ) <= error_replies_to(server, type(method))


@pytest.mark.xfail(
    strict=True,
    reason="counts are not yet derived for exclusive declarations",
)
@pytest.mark.parametrize(
    ("consumed", "consumer_count"),
    ((QUEUE, 1), (OTHER_QUEUE, 0)),
    ids=("same", "other"),
)
@pytest.mark.parametrize("cancel", DO_CANCEL, ids=lambda c: c.__name__)
def test_redeclare_exclusive_counts_consumer(
    consumed: d.ShortStr, consumer_count: int, cancel: DoTeardown
) -> None:
    server = channelled()

    declare_exclusive(server)
    receive_unwrap(server, m.BasicConsume(queue=consumed, consumer_tag=CONSUMER_TAG))
    send_unwrap(server, m.BasicConsumeOk)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))

    assert (
        lookup_unique_sendable(server, m.QueueDeclareOk).consumer_count
        == consumer_count
    )

    send_unwrap(server, m.QueueDeclareOk)
    cancel(server)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))

    assert lookup_unique_sendable(server, m.QueueDeclareOk).consumer_count == 0


@pytest.mark.xfail(
    strict=True,
    reason="counts are not yet derived for exclusive declarations",
)
def test_redeclare_exclusive_without_cancel_notify() -> None:
    server = channelled(
        replace(
            DEFAULT_NEGOTIATION_OPTIONS,
            capabilities=replace(
                DEFAULT_NEGOTIATION_OPTIONS.capabilities, consumer_cancel_notify=False
            ),
        )
    )

    declare_exclusive(server)
    consume(server)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))

    # the queue may have been deleted, silently cancelling our consumer
    assert {
        declare_ok.consumer_count
        for declare_ok in lookup_sendables(server, m.QueueDeclareOk)
    } == {0, 1}


def test_exclusive_deliveries_are_arbitrary() -> None:
    server = channelled()

    declare_exclusive(server)
    get(server)

    assert subsets_any_sendable(server, m.BasicGetOk, redelivered=mf.GEN_BIT)

    send_unwrap(server, m.BasicGetEmpty)
    consume(server)

    assert subsets_any_sendable(server, m.BasicDeliver, redelivered=mf.GEN_BIT)


@pytest.mark.xfail(
    strict=True,
    reason="counts are not yet derived for exclusive declarations",
)
@pytest.mark.parametrize("close", DO_CHANNEL_CLOSE, ids=lambda c: c.__name__)
def test_exclusive_survives_channel_close(close: DoTeardown) -> None:
    server = channelled()

    declare_exclusive(server)
    close(server)
    reopen_channel(server)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))
    declare_ok = lookup_unique_sendable(server, m.QueueDeclareOk)

    assert (declare_ok.message_count, declare_ok.consumer_count) == (mf.GEN_LONG, 0)


@pytest.mark.xfail(
    strict=True,
    reason="counts are not yet derived for exclusive declarations",
)
@pytest.mark.parametrize("close", DO_CONNECTION_CLOSE, ids=lambda c: c.__name__)
def test_exclusive_dies_with_connection(close: DoTeardown) -> None:
    server = channelled()

    declare_exclusive(server)
    close(server)
    reconnect(server)
    receive_unwrap(server, m.QueueDeclare(queue=QUEUE, exclusive=True))
    declare_ok = lookup_unique_sendable(server, m.QueueDeclareOk)

    assert (declare_ok.message_count, declare_ok.consumer_count) == (0, 0)
