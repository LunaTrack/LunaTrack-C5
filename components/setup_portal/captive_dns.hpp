#pragma once

namespace c5 {

// Captive-portal DNS on UDP 53: answers every A query with 192.168.4.1, so
// SETUP_HOST too, and every other type with an empty answer. Returns false if
// the socket cannot be created or bound; the task runs for the rest of the
// boot.
bool captive_dns_start();

} // namespace c5
