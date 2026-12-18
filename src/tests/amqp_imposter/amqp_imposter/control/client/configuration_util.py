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

from google.protobuf.message import Message

from ...model import method_fields as mf
from ...model import method_unification as mu
from .. import config_proto as cp
from .. import method_proto as mp
from ..v1 import imposter_pb2 as pb

type ConcreteMethod = (
    pb.ConnectionStart
    | pb.ConnectionStartOk
    | pb.ConnectionTune
    | pb.ConnectionTuneOk
    | pb.ConnectionOpen
    | pb.ConnectionOpenOk
    | pb.ConnectionClose
    | pb.ConnectionCloseOk
    | pb.ChannelOpen
    | pb.ChannelOpenOk
    | pb.ChannelClose
    | pb.ChannelCloseOk
    | pb.ConfirmSelect
    | pb.ConfirmSelectOk
    | pb.ExchangeDeclare
    | pb.ExchangeDeclareOk
    | pb.QueueDeclare
    | pb.QueueDeclareOk
    | pb.QueueBind
    | pb.QueueBindOk
    | pb.BasicQos
    | pb.BasicQosOk
    | pb.BasicConsume
    | pb.BasicConsumeOk
    | pb.BasicCancel
    | pb.BasicCancelOk
    | pb.BasicPublish
    | pb.BasicReturn
    | pb.BasicAck
    | pb.BasicNack
    | pb.BasicReject
    | pb.BasicDeliver
    | pb.BasicGet
    | pb.BasicGetOk
    | pb.BasicGetEmpty
    | pb.ExchangeBind
    | pb.ExchangeBindOk
)

type SelectorMethod = (
    pb.ConnectionStartSelector
    | pb.ConnectionStartOkSelector
    | pb.ConnectionTuneSelector
    | pb.ConnectionTuneOkSelector
    | pb.ConnectionOpenSelector
    | pb.ConnectionOpenOkSelector
    | pb.ConnectionCloseSelector
    | pb.ConnectionCloseOkSelector
    | pb.ChannelOpenSelector
    | pb.ChannelOpenOkSelector
    | pb.ChannelCloseSelector
    | pb.ChannelCloseOkSelector
    | pb.ConfirmSelectSelector
    | pb.ConfirmSelectOkSelector
    | pb.ExchangeDeclareSelector
    | pb.ExchangeDeclareOkSelector
    | pb.ExchangeBindSelector
    | pb.ExchangeBindOkSelector
    | pb.QueueDeclareSelector
    | pb.QueueDeclareOkSelector
    | pb.QueueBindSelector
    | pb.QueueBindOkSelector
    | pb.BasicQosSelector
    | pb.BasicQosOkSelector
    | pb.BasicConsumeSelector
    | pb.BasicConsumeOkSelector
    | pb.BasicCancelSelector
    | pb.BasicCancelOkSelector
    | pb.BasicPublishSelector
    | pb.BasicReturnSelector
    | pb.BasicAckSelector
    | pb.BasicNackSelector
    | pb.BasicRejectSelector
    | pb.BasicDeliverSelector
    | pb.BasicGetSelector
    | pb.BasicGetOkSelector
    | pb.BasicGetEmptySelector
)

type PatternMethod = (
    pb.ConnectionStartPattern
    | pb.ConnectionStartOkPattern
    | pb.ConnectionTunePattern
    | pb.ConnectionTuneOkPattern
    | pb.ConnectionOpenPattern
    | pb.ConnectionOpenOkPattern
    | pb.ConnectionClosePattern
    | pb.ConnectionCloseOkPattern
    | pb.ChannelOpenPattern
    | pb.ChannelOpenOkPattern
    | pb.ChannelClosePattern
    | pb.ChannelCloseOkPattern
    | pb.ConfirmSelectPattern
    | pb.ConfirmSelectOkPattern
    | pb.ExchangeDeclarePattern
    | pb.ExchangeDeclareOkPattern
    | pb.ExchangeBindPattern
    | pb.ExchangeBindOkPattern
    | pb.QueueDeclarePattern
    | pb.QueueDeclareOkPattern
    | pb.QueueBindPattern
    | pb.QueueBindOkPattern
    | pb.BasicQosPattern
    | pb.BasicQosOkPattern
    | pb.BasicConsumePattern
    | pb.BasicConsumeOkPattern
    | pb.BasicCancelPattern
    | pb.BasicCancelOkPattern
    | pb.BasicPublishPattern
    | pb.BasicReturnPattern
    | pb.BasicAckPattern
    | pb.BasicNackPattern
    | pb.BasicRejectPattern
    | pb.BasicDeliverPattern
    | pb.BasicGetPattern
    | pb.BasicGetOkPattern
    | pb.BasicGetEmptyPattern
)


def amqp_table(table: mf.Table) -> pb.AmqpTable:
    return mp.table_to_proto(table, mp.STRUCTURED_TABLE_DEPTH)


def amqp_table_values(table: pb.AmqpTable) -> mf.Table:
    return mp.table_from_proto(table)


def wrap_in_method_oneof[C: Message](container: type[C], method: Message) -> C:
    (oneof,) = container.DESCRIPTOR.oneofs
    (field_name,) = (
        field.name for field in oneof.fields if field.message_type == method.DESCRIPTOR
    )

    return container(**{field_name: method})


def selector(method: SelectorMethod) -> pb.Selector:
    return wrap_in_method_oneof(pb.Selector, method)


def pattern(method: PatternMethod) -> pb.Pattern:
    return wrap_in_method_oneof(pb.Pattern, method)


def pattern_matches(pattern: PatternMethod, method: ConcreteMethod) -> bool:
    return mu.unifiable(
        cp.pattern_from_proto(wrap_in_method_oneof(pb.Pattern, pattern)),
        mp.from_proto(wrap_in_method_oneof(pb.Method, method)),
    )


def weighted(method: SelectorMethod, weight: int | None = None) -> pb.Weighted:
    return pb.Weighted(selector=selector(method), weight=weight)


def when_receive(method: PatternMethod, then_send: PatternMethod) -> pb.Scripted:
    return pb.Scripted(received=pattern(method), then_send=pattern(then_send))


def when_send(method: PatternMethod, then_send: PatternMethod) -> pb.Scripted:
    return pb.Scripted(sent=pattern(method), then_send=pattern(then_send))
