// OTA engine harness tests: the real ota_session / ota_pull / ota_release /
// ota_offer code running against the fake ESP-IDF layer in stub_esp.cpp.
// Everything here is synthetic: scripted HTTP responses, a fake partition
// table, a fake clock. No device, no network, no secrets.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <mbedtls/sha256.h>

#include "fake_esp.hpp"
#include "ota_image.hpp"
#include "ota_offer.hpp"
#include "ota_pull.hpp"
#include "ota_session.hpp"

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond, msg)                                        \
  do {                                                          \
    ++g_checks;                                                 \
    if (!(cond)) {                                              \
      ++g_failures;                                             \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
    }                                                           \
  } while (0)

// Stand-in for a real ESP32-S3 application image prefix (same offsets as
// the fixture in test_ota.cpp), padded to a synthetic full-image size.
std::vector<uint8_t> make_image(const char* version, size_t total_size) {
  std::vector<uint8_t> image(total_size, 0);
  image[0] = 0xE9;
  image[12] = 0x09;  // ESP32-S3 chip id, LE
  image[13] = 0x00;
  image[32] = 0x32;  // app descriptor magic 0xABCD5432, LE
  image[33] = 0x54;
  image[34] = 0xCD;
  image[35] = 0xAB;
  std::memcpy(image.data() + 48, version, std::strlen(version));
  std::memcpy(image.data() + 80, "layout_carousel",
              std::strlen("layout_carousel"));
  for (size_t i = ota::kImagePrefixBytes; i < total_size; ++i) {
    image[i] = static_cast<uint8_t>(i & 0x5A);
  }
  return image;
}

std::string sha256_hex(const std::vector<uint8_t>& data) {
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, data.data(), data.size());
  unsigned char digest[32];
  mbedtls_sha256_finish(&ctx, digest);
  mbedtls_sha256_free(&ctx);
  static const char* hex = "0123456789abcdef";
  std::string out;
  for (unsigned char byte : digest) {
    out += hex[byte >> 4];
    out += hex[byte & 0xF];
  }
  return out;
}

fake::Hop ok_hop(std::vector<uint8_t> body) {
  fake::Hop hop;
  hop.status = 200;
  hop.content_length = static_cast<int64_t>(body.size());
  hop.body = std::move(body);
  return hop;
}

const char* kReleaseUrl =
    "https://github.com/a9650615/esp32-rlcd-standalone/releases/download/"
    "v0.1.57/layout_carousel-0.1.57.bin";

// ------------------------------------------------------------------ Stage 0
// The fake SHA-256 must itself be right before any checksum assertion in
// this file means anything. Known vector: SHA-256("abc").
void test_fake_sha256_vector() {
  fake::reset();
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  CHECK(mbedtls_sha256_starts(&ctx, 0) == 0, "sha starts");
  const unsigned char abc[] = "abc";
  CHECK(mbedtls_sha256_update(&ctx, abc, 3) == 0, "sha update");
  unsigned char digest[32];
  CHECK(mbedtls_sha256_finish(&ctx, digest) == 0, "sha finish");
  mbedtls_sha256_free(&ctx);
  static const char* hex = "0123456789abcdef";
  std::string out;
  for (unsigned char byte : digest) {
    out += hex[byte >> 4];
    out += hex[byte & 0xF];
  }
  CHECK(out ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "fake SHA-256 matches the FIPS vector for \"abc\"");
}

// ------------------------------------------------------------------ Stage 1
// A binary permit may be claimed by one task and released after cleanup by
// another. A mutex cannot: FreeRTOS asserts on the wrong-task give, which
// on the device is precisely the crash this stage removes.
void test_permit_cross_task_release() {
  fake::reset();
  fake::set_current_task(1);
  CHECK(ota::claim_write_lock(), "first claim succeeds");
  CHECK(!ota::claim_write_lock(), "second claim by same task refused");
  fake::set_current_task(2);
  CHECK(!ota::claim_write_lock(), "second claim by other task refused while held");
  ota::release_write_lock();  // cleanup done by the pull task, not the claimer
  CHECK(fake::semaphore_violations() == 0,
        "cross-task release produces no semaphore violation");
  fake::set_current_task(1);
  CHECK(ota::claim_write_lock(), "permit claimable again after release");
  ota::release_write_lock();
  CHECK(fake::semaphore_violations() == 0, "no violations at test end");
}

// esp_ota_begin() can assign a handle and still fail (it erases after
// assigning). The handle must be aborted, not stored and leaked into a
// later write.
void test_begin_failure_aborts_handle() {
  fake::reset();
  fake::set_current_task(1);
  fake::set_begin_mode(fake::BeginMode::kFailAfterHandle);
  {
    ota::Session session(1024);
    const std::vector<uint8_t> image = make_image("0.1.57", 512);
    const esp_err_t result = session.write(image.data(), image.size());
    CHECK(result != ESP_OK, "write reports the begin failure");
  }
  CHECK(fake::log_contains("ota_begin_failed_handle_leaked"),
        "fake really handed out a handle before failing");
  CHECK(fake::log_contains("ota_abort"),
        "session aborts the handle esp_ota_begin handed out");
  CHECK(!fake::log_contains("ota_write_bad_handle"),
        "no write attempted against the leaked handle");
}

// A declared size larger than the actual slot must be refused before the
// slot is erased, not discovered by esp_ota_begin() after the quiesce.
void test_oversize_refused_before_begin() {
  fake::reset();
  fake::set_current_task(1);
  {
    ota::Session session(0x300000 + 1);  // one byte over the 3 MiB slot
    const std::vector<uint8_t> image = make_image("0.1.57", 512);
    const esp_err_t result = session.write(image.data(), image.size());
    CHECK(result != ESP_OK, "oversize update refused");
  }
  CHECK(!fake::log_contains("ota_begin:"),
        "oversize update never reaches esp_ota_begin (nothing erased)");
}

// Verified pull, checksum mismatch: the Session is aborted and the link
// released before the write permit is handed back, and the permit handover
// (claimed by the handler task, released by the pull task) is legal.
void test_pull_failure_releases_after_cleanup() {
  fake::reset();
  fake::set_current_task(1);  // handler task claims
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  const std::string wrong_sha = sha256_hex(std::vector<uint8_t>{1, 2, 3});
  CHECK(ota::start_pull(kReleaseUrl, wrong_sha, image.size(), "v0.1.57"),
        "verified pull starts");
  fake::run_last_task(2);  // pull task
  CHECK(fake::semaphore_violations() == 0,
        "pull task release is a legal permit handover");
  const int abort_at = fake::index_of("ota_abort");
  const int link_at = fake::index_of("link_release");
  const int give_at = fake::index_of("sem_give");
  CHECK(abort_at >= 0, "session aborted on checksum mismatch");
  CHECK(link_at > abort_at, "link released after session cleanup");
  CHECK(give_at > link_at, "permit released only after cleanup");
  CHECK(fake::armed_slot().empty(), "checksum mismatch never arms the slot");
  fake::set_current_task(1);
  CHECK(ota::claim_write_lock(), "permit free again after failed pull");
  ota::release_write_lock();
}

// Verified pull, success: the slot is armed and the permit stays held (the
// real code reboots immediately; a second write must be impossible until
// then) with no cross-task release.
void test_pull_success_holds_permit() {
  fake::reset();
  fake::set_current_task(1);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  CHECK(ota::start_pull(kReleaseUrl, sha256_hex(image), image.size(),
                        "v0.1.57"),
        "verified pull starts");
  fake::run_last_task(2);
  CHECK(fake::armed_slot() == "ota_1", "success arms the inactive slot");
  CHECK(fake::restart_requested(), "pull task restarts after arming");
  CHECK(fake::semaphore_violations() == 0, "no semaphore violation on success");
  CHECK(fake::log_count("sem_give") == 0,
        "permit not released after arming (held to reboot)");
  fake::set_current_task(3);
  CHECK(!ota::claim_write_lock(), "second write refused while armed");
}

// ------------------------------------------------------------------ Stage 2
// One immutable offer generation per published offer. A stale page (or the
// panel, showing an older check's answer) must be able neither to consume
// nor to clear the current offer: consume with the wrong generation is a
// no-op, not a deletion of somebody else's live offer.
ota::Offer make_offer(const char* tag) {
  ota::Offer offer;
  offer.tag = tag;
  offer.asset_name = "layout_carousel.bin";
  offer.url = kReleaseUrl;
  offer.size = 512;
  offer.sha256_hex = sha256_hex(make_image("0.1.57", 512));
  return offer;
}

void test_offer_stale_consume_preserves_current() {
  fake::reset();
  fake::set_now_us(1'000'000);
  const uint64_t gen_a = ota::publish_offer(make_offer("v0.1.57"));
  const uint64_t gen_b = ota::publish_offer(make_offer("v0.1.58"));
  CHECK(gen_a != 0 && gen_b == gen_a + 1, "generations strictly increase");
  const ota::Offer stale = ota::consume_offer(gen_a);
  CHECK(stale.generation == 0, "superseded generation cannot be consumed");
  const ota::Offer current = ota::consume_offer(gen_b);
  CHECK(current.generation == gen_b && current.tag == "v0.1.58",
        "current offer survives a stale consume attempt");
  CHECK(ota::consume_offer(gen_b).generation == 0,
        "consumed offer is one-time");
}

void test_offer_panel_cannot_take_portal_offer() {
  fake::reset();
  fake::set_now_us(2'000'000);
  // Panel checked first and displays its answer (generation P). A portal
  // check then publishes Q. The panel's install press names P: it must
  // refuse, and Q must remain installable from the portal page that
  // displayed it.
  const uint64_t gen_panel = ota::publish_offer(make_offer("v0.1.57"));
  const uint64_t gen_portal = ota::publish_offer(make_offer("v0.1.58"));
  CHECK(ota::consume_offer(gen_panel).generation == 0,
        "panel cannot install the portal's newer offer");
  const ota::Offer portal = ota::consume_offer(gen_portal);
  CHECK(portal.tag == "v0.1.58", "portal offer intact for its own page");
}

void test_offer_bound_invalidate_and_peek() {
  fake::reset();
  fake::set_now_us(2'500'000);
  const uint64_t gen_a = ota::publish_offer(make_offer("v0.1.57"));
  CHECK(ota::current_offer_generation() == gen_a, "peek names the live offer");
  CHECK(ota::current_offer_generation() == gen_a, "peek does not consume");
  const uint64_t gen_b = ota::publish_offer(make_offer("v0.1.58"));
  // Cancelling the superseded generation must not touch the live one.
  ota::invalidate_offer(gen_a);
  CHECK(ota::current_offer_generation() == gen_b,
        "bound invalidate of old generation leaves current intact");
  // Generation 0 names nothing.
  ota::invalidate_offer(0);
  CHECK(ota::current_offer_generation() == gen_b,
        "invalidate(0) clears nothing");
  // The fresh-no-offer pattern: peek then invalidate that generation.
  ota::invalidate_offer(ota::current_offer_generation());
  CHECK(ota::current_offer_generation() == 0,
        "peek+bound-invalidate cancels the current offer");
  CHECK(ota::consume_offer(gen_b).generation == 0,
        "cancelled offer cannot be consumed");
}

void test_offer_expiry() {
  fake::reset();
  fake::set_now_us(3'000'000);
  const uint64_t gen = ota::publish_offer(make_offer("v0.1.57"));
  fake::set_now_us(3'000'000 + ota::kOfferTtlMs * 1000 + 1000);
  CHECK(ota::consume_offer(gen).generation == 0, "expired offer refused");
  CHECK(ota::consume_offer(0).generation == 0,
        "expired offer not consumable as 'current' either");
}

void test_stale_form_gen_cannot_start_pull() {
  fake::reset();
  fake::set_current_task(1);
  fake::set_now_us(4'000'000);
  const uint64_t gen_old = ota::publish_offer(make_offer("v0.1.57"));
  const uint64_t gen_new = ota::publish_offer(make_offer("v0.1.58"));
  // A stale portal page submits the old generation: the handler's consume
  // finds nothing, so no pull may start.
  const ota::Offer stale = ota::consume_offer(gen_old);
  if (stale.generation != 0) {
    ota::start_pull(stale.url, stale.sha256_hex, stale.size, stale.tag);
  }
  CHECK(!fake::log_contains("http_init"),
        "stale form generation starts no download");
  // The current page's generation still installs, through the real pull.
  const ota::Offer current = ota::consume_offer(gen_new);
  CHECK(current.generation == gen_new, "current offer consumable after stale try");
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  CHECK(ota::start_pull(current.url, sha256_hex(image), image.size(), "v0.1.57"),
        "current generation starts the verified pull");
  fake::run_last_task(2);
  CHECK(fake::armed_slot() == "ota_1", "current generation pull arms the slot");
  CHECK(fake::semaphore_violations() == 0, "no violations");
}

// Restart scheduling: timer first, dedicated one-shot task as fallback,
// never a synchronous restart in the caller's context. Only when neither
// can be created does it report false (the caller then tells the user to
// restart manually; the write permit stays held until that reboot).
void test_schedule_restart_fallbacks() {
  fake::reset();
  CHECK(ota::schedule_restart_after_response(1500), "timer path schedules");
  CHECK(fake::log_contains("timer_start_once"), "one-shot timer started");
  CHECK(fake::delayed_restart_tasks() == 0, "no fallback task on timer path");
  CHECK(!fake::restart_requested(), "no synchronous restart on timer path");

  fake::reset();
  fake::set_timer_create_fails(true);
  CHECK(ota::schedule_restart_after_response(1500),
        "task fallback schedules when timer creation fails");
  CHECK(fake::log_contains("task_create"), "fallback task created");
  CHECK(!fake::restart_requested(),
        "fallback does not restart synchronously in the caller");
  fake::run_last_task(7);
  CHECK(fake::restart_requested(), "fallback task restarts after its delay");

  fake::reset();
  fake::set_timer_create_fails(true);
  fake::set_timer_start_fails(true);
  CHECK(ota::schedule_restart_after_response(1500),
        "task fallback schedules when timer start fails");

  fake::reset();
  fake::set_timer_create_fails(true);
  fake::set_task_create_fails(true);
  CHECK(!ota::schedule_restart_after_response(1500),
        "false only when neither mechanism exists");
  CHECK(!fake::restart_requested(), "no restart attempted on total failure");
  CHECK(fake::semaphore_violations() == 0, "no violations");
}

}  // namespace

int main() {
  test_fake_sha256_vector();
  test_permit_cross_task_release();
  test_begin_failure_aborts_handle();
  test_oversize_refused_before_begin();
  test_pull_failure_releases_after_cleanup();
  test_pull_success_holds_permit();
  test_offer_stale_consume_preserves_current();
  test_offer_panel_cannot_take_portal_offer();
  test_offer_bound_invalidate_and_peek();
  test_offer_expiry();
  test_stale_form_gen_cannot_start_pull();
  test_schedule_restart_fallbacks();
  std::printf("ota_engine: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
