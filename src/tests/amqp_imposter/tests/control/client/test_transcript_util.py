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

from amqp_imposter.amqp import method_framing as fr
from amqp_imposter.control import client as cl
from amqp_imposter.control.v1 import imposter_pb2 as pb


def test_format_raw_amqp() -> None:
    raw_amqp = pb.AmqpValue(raw_amqp=fr.encode_table_value(((),)))
    deliver = pb.BasicDeliver(
        properties=pb.MessageProperties(headers=pb.AmqpTable(entries={"x": raw_amqp}))
    )

    assert "raw_amqp: <+2 levels>" in cl.format_method(deliver)
