# Reliability repair rules

- Capture history uses externally synchronized immutable blocks with a copied active tail so saving does not copy the complete history while holding the receive lock.
- TCP sequence progress uses half-range serial arithmetic with separate initialization flags so wraparound and wire value zero remain valid.
- IPv4-only control generation rejects unsupported address families rather than fabricating packets with invalid addresses.
- Outbound TCP drops are not retained in the inbound replay cache because they have no replay consumer.
