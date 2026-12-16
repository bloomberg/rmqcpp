"""Copyright 2020-2023 Bloomberg Finance L.P.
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
import uuid

import pytest
from ..rmqapitests.integration_test import RmqTest

pytestmark = pytest.mark.capability("producer")

UNROUTABLE_KEY = "no-queue-is-bound-with-this-key"


class TestReturnCorrelation(RmqTest):
    """A mandatory publish the broker cannot route comes back as a
    Basic.Return, which carries no delivery tag. The library has to work out
    which publish it belongs to from the returned content alone.

    librmq_producer calls waitForConfirms() with no timeout before exiting, so
    it only terminates once every publish has been settled. Process exit is
    therefore the assertion: a return the library cannot correlate leaves the
    publish outstanding and the producer never finishes.
    """

    def publish(self, queue, routing_key, message_id=None, send=1):
        parameters = [
            "--queue",
            queue,
            "--routingKey",
            routing_key,
            "--send",
            str(send),
        ]
        if message_id is not None:
            parameters.extend(["--messageId", message_id])
        return self.start_perftest_executable(parameters)

    def assert_settles(self, process):
        assert self.timed_expect_true(lambda: process.poll() is not None, timeout=60)
        assert process.poll() == 0

    def publish_unroutable(self, queue, message_id=None, send=1):
        try:
            self.assert_settles(self.publish(queue, UNROUTABLE_KEY, message_id, send))
            # The producer declares this queue, so it exists. Nothing should
            # have reached it, or the publish was routable and the test would
            # pass without a Basic.Return ever being sent.
            assert self.get_message_count(queue, zero_if_not_exists=True) == 0
        finally:
            self.delete_queue_if_exists(queue)

    def test_unroutable_non_guid_message_id_settles(self):
        """The reported defect. A message-id which is not a GUID string left
        the publish unsettled until waitForConfirms timed out.
        """
        self.publish_unroutable("return-correlation-non-guid", "position-1.100.200")

    def test_unroutable_guid_message_id_settles(self):
        """The case which already worked, because the identifier could be
        parsed back out of the message-id.
        """
        self.publish_unroutable("return-correlation-guid", str(uuid.uuid4()))

    def test_unroutable_generated_message_id_settles(self):
        """No message-id, so the library puts its own identifier there."""
        self.publish_unroutable("return-correlation-generated")

    def test_unroutable_repeated_message_id_settles(self):
        """Two publishes carrying one message-id are two messages, and each
        return has to settle its own publish.
        """
        self.publish_unroutable(
            "return-correlation-repeated", "position-1.100.200", send=2
        )

    def test_routable_publish_still_acks(self):
        """The routable path is unaffected by correlating on an identifier of
        the library's own.
        """
        queue = "return-correlation-routable"
        try:
            self.assert_settles(self.publish(queue, queue, "position-2.200.300"))
            assert self.timed_expect_true(lambda: self.get_message_count(queue) == 1)
        finally:
            self.delete_queue_if_exists(queue)
