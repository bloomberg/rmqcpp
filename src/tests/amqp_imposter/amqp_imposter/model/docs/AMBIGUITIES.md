We err on the side of weaker rules in order to capture the whole state space.
If the spec does not specify something adequately, it may be left deliberately Unrepresentable, so that a client does not depend on it.
These interpretative judgements are listed here.

-----------

- "Published messages are assigned ascending sequence numbers, starting at 1 with the first Confirm.Select method."
  "The server MUST acknowledge all messages received after the channel was put into confirm mode."
  - Numbering starts when `confirm.select` is received; publishes that come after `confirm.select` was sent need to be confirmed.
  - However the confirms are held back until `confirm.select-ok` is sent.
  - This is the interpretation that makes sense, and allows consistency from the point of view of the client.

- "The requested QoS applies to all active consumers until a new QoS is defined."
  - New prefetch-count updates existing consumers.
  - Takes effect after `basic.qos-ok` for consistency from the client point of view.

- "After sending this method, any received methods except Close and Close-OK MUST be discarded."
  - A client close doesn't make the server give up on any pending owed replies.
  - The server orders `close-ok` after any currently pending replies.
  - If a reply is an error, we get a two-way close handshake.
  - Confirms, returns, deliveries can still be sent until the `close-ok`, but they don't _have_ to.

- "Unroutable mandatory or immediate messages are acknowledged right after the Basic.Return method."
  - In practice acks and nacks may come in between.
  - So "right after" isn't fully followed, and we prefer to weaken the guarantee, so anything can come in between.

- "The server could not complete the method because it lacked sufficient resources. This may be due to the client creating too many of some type of entity."
  - RESOURCE_ERROR (506) is left as opt-in and not forced.

- "The server-assigned and channel-specific delivery tag"
  - `basic.get-empty` does not use up a tag.

- "If set, the server will not respond to the method. The client should not wait for a reply method. If the server could not complete the method it will raise a channel or connection exception."
  - no-wait methods and `basic.publish` don't owe replies but optional errors have to be offered for them.
  - When we send something ordered after these errors we have to discard them.
  - This naturally fits the weights and scripts configuration model.

- "In methods where the queue name may be blank, and that has no specific significance, this refers to the 'current' queue for the channel, meaning the last queue that the client declared on the channel. If the client did not declare a queue, and the method needs a queue name, this will result in a 502 (syntax error) channel exception."
  - `queue.bind` also has a "queue-known" rule that names NOT_FOUND (404) for the same failure, so both 404 and SYNTAX_ERROR (502) will be offered for it.
  - `basic.consume` and `basic.get` have no such rule, so only 502 applies.

- "The queue name identifies the queue within the vhost."
  - A delivery with the same body or tag delivered via another queue must still be representable.
  - Despite the spec "the server SHOULD deliver it to the original client if possible", another client can get a redelivery in practice. Also see below...

- "This indicates that the message has been previously delivered to this or another client."
  - A message requeued during the session is always redelivered with redelivered set, as seeing the same delivery twice is useful for testing by default.
  - The downside is we can't currently represent "requeued message delivered to someone else" so this could be loosened when we come up with a good way to do this.
  - In particular, we could find a way to weight arbitraries, or at least arbitraries when they concrete (to weight a known redelivery to 0).
  - Every other delivery has an arbitrary redelivered flag, since it may have been delivered to another consumer.

- "Specifies highest channel number that the server permits. Usable channel numbers are in the range 1..channel-max. Zero indicates no specified limit."
  - We take "no specified limit" to mean effectively unlimited, as that is the common reading in practice.
  - channel-max = 0 from the client is accepted IFF the server also offered 0.
  - frame-max is treated the same way.

- "If the client specifies a channel max that is higher than the value provided by the server, the server MUST close the connection without attempting a negotiated close. The server may report the error in some fashion to assist implementors."
  - In practice `connection.close` (NOT_ALLOWED) is common, but we prefer unrepresentable here as the error is unspecified; frame-max is treated the same way.

- "This method signals to the client that the connection is ready for use."
  - A pipelined `connection.close` is answered with `connection.open-ok` and then `connection.close-ok`.
  - Repeated `connection.start-ok`, `connection.tune-ok` or `connection.open`, or a `connection.close-ok` on an open connection, is unrepresentable, which in practice means the TCP socket drops; the spec does not seem to prescribe.
  - Closes may be sent while `connection.open-ok` is pending.

- "close-channel = C:CLOSE S:CLOSE-OK / S:CLOSE C:CLOSE-OK"
  - After a client `channel.close` or `connection.close`, the server silently discards other methods until it sends `close-ok`, including a repeated close; none is answered or treated as CHANNEL_ERROR. The exceptions are a client `connection.close` after a client `channel.close`, which still closes the connection, and a client `close-ok`, which is unrepresentable.

- "The server MUST deliver messages of the same priority in order irrespective of their individual persistence."
  - Requeued messages can be redelivered in any order and interleaved with fresh ones.
  - Priority has no effect. (Note: perhaps it could be modelled for exclusive queues?)

- "Specifies a prefetch window in terms of whole messages. This field may be used in combination with the prefetch-size field; a message will only be sent in advance if both prefetch windows (and those at the channel and connection level) allow it. The prefetch-count is ignored if the no-ack option is set."
  - Unacknowledged `get-ok`s count toward the window and can block consumer deliveries.
  - Full prefetch windows will not block `basic.get`.
  - no-ack consumers ignore the window.

- "The client may receive an arbitrary number of messages in between sending the cancel method and receiving the cancel-ok reply."
  - This is true until `basic.cancel-ok` is sent, or until a no-wait `basic.cancel` is received.
  - As with close handshakes, the cancel handshake can be two-way.

- "If the queue does not exist the server MUST ignore the cancel method, so long as the consumer tag is valid for that channel."
  - The case of a nonexistent consumer tag seems unspecified, so it is unrepresentable (rather than an in-protocol error.)
  - Any extra `basic.cancel`s pipelined before cancel-ok are also answered with `cancel-ok`s.

- "The server MUST NOT deliver the message to the same client within the context of the current channel. The recommended strategy is to attempt to deliver the message to an alternative consumer, and if that is not possible, to move the message to a dead-letter queue. The server MAY use more sophisticated tracking to hold the message on the queue and redeliver it to the same client at a later stage."
  - A requeued message may be redelivered straight away to the same consumer on the same channel, as a consumer can see duplicate deliveries.

- "The server confirms messages by sending Basic.Ack methods referring to these sequence numbers."
  - A server nack's requeue bit is arbitrary, since "Clients receiving the Nack methods should ignore this flag" -- so we allow both values.

- "use-channel = ... / functional-class"
  - Each class has its own grammar which orders replies _within_ a class.
  - For simplicity, we strengthen this so that replies go out in FIFO order, regardless of class.
  - This could probably be weakened. We could replace `revealing_line` with a more general form like a dependency graph in the future.

-----------

All quotes reference https://www.rabbitmq.com/resources/specs/amqp0-9-1.extended.xml.

