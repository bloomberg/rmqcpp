Everything here is downstream of topology being a shared resource.

There is no persistent broker state; anything is fair game on a connection as long as it does not contradict the state of the interaction.
If your client declares an exchange, that does not permanently make the exchange exist inside the AMQP server you are talking to.
For example, in the imposter, publishing to an undeclared exchange will not deterministically produce a channel error and publishing to a declared one may still 404.

In practice, vhosts are shared resources and their topologies volatile.
All those states -- existence and non-existence, changed arguments, changed message counts, etc. -- need to be represented by the model, so it does not need to track past declarations and bindings.

Exclusive queues are still shared resources. One extra restriction applies: consumer count is derived from the actual number of consumers on this connection IF AND ONLY IF it is reported in reply to a successful, non-passive, exclusive declaration or redeclaration by our connection.

Exclusive queues are known to the connection, so some mismatches seem possible; e.g., it seems like redeclarations of exclusive queues need to actually be resolved.
That is not actually the case because an operator can delete an exclusive queue.
So, exclusive queues behave the same as any other queue here.

Auto-delete also seems like it has to be enforced, that is, after reconsuming we should encounter a disappeared queue.
But -- the queue name could've been declared by another connection in the meantime!
So, exclusive queues behave the same as any other queue here too.

Known gaps:
- In exclusive queues the consumer count is arbitrary rather than the number of our consumers on the queue.
- Newly declared exclusive queues don't always report zero messages.
