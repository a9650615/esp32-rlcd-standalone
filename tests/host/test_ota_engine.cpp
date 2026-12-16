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
#include "ota_release.hpp"
#include "ota_release_trust.hpp"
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
  image[3] = 0x4F;  // spi_size nibble 4 = 16 MiB flash class (target board)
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

ota::Offer make_offer(const char* tag) {
  ota::Offer offer;
  offer.tag = tag;
  offer.asset_name = "layout_carousel.bin";
  offer.url = kReleaseUrl;
  offer.size = 512;
  offer.sha256_hex = sha256_hex(make_image("0.1.57", 512));
  return offer;
}

// ------------------------------------------------------- Stage C (review r3)
// The verified route proves the supported configuration before erase:
// flash capacity, PSRAM, and factory / ota_0 / ota_1 / otadata each
// matching this repo's fixed partition table field by field. Any
// single-field deviation refuses before connecting.
void corrupt_case(const char* label, fake::PartitionField field,
                  uint32_t value, const char* what) {
  fake::reset();
  fake::corrupt_partition(label, field, value);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result != ota::PullResult::Armed, what);
  CHECK(!fake::log_contains("http_init"), "refused before connecting");
  CHECK(!fake::log_contains("ota_begin:"), "nothing erased");
}

void test_partition_profile_exactness() {
  using F = fake::PartitionField;
  corrupt_case("otadata", F::kOffset, 0x11000, "otadata offset mismatch refused");
  corrupt_case("otadata", F::kSize, 0x1000, "otadata size mismatch refused");
  corrupt_case("otadata", F::kSubtype, 0x02, "otadata subtype mismatch refused");
  corrupt_case("factory", F::kOffset, 0x21000, "factory offset mismatch refused");
  corrupt_case("factory", F::kSize, 0x200000, "factory size mismatch refused");
  corrupt_case("factory", F::kType, 1, "factory type mismatch refused");
  corrupt_case("ota_0", F::kOffset, 0x330000, "ota_0 offset mismatch refused");
  corrupt_case("ota_0", F::kSubtype, 0x11, "ota_0 subtype mismatch refused");
  corrupt_case("ota_1", F::kSize, 0x200000, "ota_1 size mismatch refused");
  corrupt_case("ota_1", F::kSubtype, 0x10, "ota_1 subtype mismatch refused");

  fake::reset();
  fake::remove_partition("ota_1");
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  const ota::PullResult missing = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(missing != ota::PullResult::Armed, "missing ota_1 refused");
  CHECK(!fake::log_contains("http_init"), "missing partition: never connected");
}

void test_capacity_profile_exactness() {
  fake::reset();
  fake::set_flash_bytes(8u << 20);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result != ota::PullResult::Armed, "8 MiB flash refused (target is 16)");
  CHECK(!fake::log_contains("http_init"), "flash mismatch: never connected");

  fake::reset();
  fake::set_psram_bytes(4u << 20);
  result = ota::pull_from_url(kReleaseUrl, sha256_hex(image), image.size(),
                              "v0.1.57");
  CHECK(result != ota::PullResult::Armed,
        "4 MiB PSRAM refused (target class is 8 MiB)");
  CHECK(!fake::log_contains("http_init"), "PSRAM mismatch: never connected");

  // Manual rescue is unchanged by the profile: a manual pull on the same
  // mismatched device still proceeds (operator explicitly chose the URL).
  fake::reset();
  fake::set_psram_bytes(0);
  fake::script_hops({ok_hop(image)});
  const ota::PullResult manual =
      ota::pull_from_url("https://example.com/fw.bin");
  CHECK(manual == ota::PullResult::Armed,
        "manual rescue ignores the verified-route profile");
}

// ------------------------------------------------------- Stage B (review r3)
// Form-field presence is by NAME: a stale/edited page carrying legacy
// verified-install fields (sha256=, size=) must be refused at any value,
// including empty - the value check let `sha256=` slip to the manual route.
void test_form_field_presence_by_name() {
  CHECK(ota::form_field_present("url=https://x&sha256=", "sha256"),
        "empty legacy field is still present");
  CHECK(ota::form_field_present("sha256", "sha256"),
        "valueless field is present");
  CHECK(!ota::form_field_present("url=https://x", "sha256"),
        "absent field is not present");
  CHECK(!ota::form_field_present("xsha256=abc", "sha256"),
        "name suffix is a different field");
  CHECK(ota::form_field_present("a=1&size=512&b=2", "size"),
        "middle field present");
  CHECK(ota::form_field_present("size=5", "size"), "only field present");
}

// The generation field must be exactly one complete decimal: duplicates,
// empty, signed, spaced, junk-suffixed, zero and overflowing values are
// all refusals, never a strtoull best-effort.
void test_generation_field_single_complete_decimal() {
  uint64_t gen = 0;
  CHECK(ota::parse_single_generation_field("pw=x&gen=7", "gen", gen) &&
            gen == 7,
        "single decimal parses");
  CHECK(!ota::parse_single_generation_field("gen=7&gen=8", "gen", gen),
        "duplicate gen refused");
  CHECK(!ota::parse_single_generation_field("gen=", "gen", gen),
        "empty gen refused");
  CHECK(!ota::parse_single_generation_field("pw=x", "gen", gen),
        "missing gen refused");
  CHECK(!ota::parse_single_generation_field("gen=0", "gen", gen),
        "zero gen refused");
  CHECK(!ota::parse_single_generation_field("gen=-1", "gen", gen),
        "negative gen refused");
  CHECK(!ota::parse_single_generation_field("gen=+7", "gen", gen),
        "signed gen refused");
  CHECK(!ota::parse_single_generation_field("gen=7 ", "gen", gen),
        "trailing space refused");
  CHECK(!ota::parse_single_generation_field("gen= 7", "gen", gen),
        "leading space refused");
  CHECK(!ota::parse_single_generation_field("gen=7x", "gen", gen),
        "junk suffix refused");
  CHECK(!ota::parse_single_generation_field("gen=18446744073709551616",
                                            "gen", gen),
        "overflowing gen refused");
  CHECK(ota::parse_single_generation_field("gen=18446744073709551615", "gen",
                                           gen) &&
            gen == 18446744073709551615ULL,
        "uint64 max parses");
  CHECK(ota::parse_single_generation_field("gen=007", "gen", gen) && gen == 7,
        "leading zeros are still one complete decimal");
}

// The portal install adapter chain, end to end over the real store: a
// well-formed single gen consumes; a duplicated gen is refused before
// any consume and leaves the live offer untouched.
void test_portal_form_adapter_chain() {
  fake::reset();
  fake::set_now_us(5'000'000);
  const uint64_t gen = ota::publish_offer(make_offer("v0.1.57"));
  uint64_t parsed = 0;
  const std::string body = "pw=x&gen=" + std::to_string(gen);
  CHECK(ota::parse_single_generation_field(body, "gen", parsed) &&
            parsed == gen,
        "portal body parses to the published generation");
  CHECK(ota::consume_offer(parsed).generation == gen, "parsed gen consumes");

  fake::reset();
  fake::set_now_us(6'000'000);
  const uint64_t gen2 = ota::publish_offer(make_offer("v0.1.58"));
  const std::string dup = "gen=" + std::to_string(gen2) + "&gen=" +
                          std::to_string(gen2);
  uint64_t parsed2 = 0;
  CHECK(!ota::parse_single_generation_field(dup, "gen", parsed2),
        "duplicated gen refused at the adapter");
  CHECK(ota::current_offer_generation() == gen2,
        "refusal left the live offer untouched");
  CHECK(ota::consume_offer(gen2).tag == "v0.1.58",
        "live offer still installable by its own page");
}

// Panel tracker: leaving the settings flow cancels only the generation
// the panel displayed; a portal offer published meanwhile survives. A
// failed (old) query makes no tracker call and revokes nothing.
void test_panel_tracker_leave_and_failure() {
  fake::reset();
  fake::set_now_us(7'000'000);
  const uint64_t gen_panel = ota::publish_offer(make_offer("v0.1.57"));
  ota::panel_offer_displayed(gen_panel);
  const uint64_t gen_portal = ota::publish_offer(make_offer("v0.1.58"));
  ota::panel_offer_cancel();  // leave the settings flow
  CHECK(ota::current_offer_generation() == gen_portal,
        "leave cancels own generation only");
  CHECK(ota::consume_offer(gen_portal).tag == "v0.1.58",
        "portal offer intact after panel leave");

  fake::reset();
  fake::set_now_us(8'000'000);
  const uint64_t gen_own = ota::publish_offer(make_offer("v0.1.57"));
  ota::panel_offer_displayed(gen_own);
  ota::panel_offer_cancel();
  CHECK(ota::current_offer_generation() == 0,
        "leave cancels the panel's own offer");

  fake::reset();
  fake::set_now_us(9'000'000);
  const uint64_t gen_still = ota::publish_offer(make_offer("v0.1.57"));
  ota::panel_offer_displayed(gen_still);
  // A failed re-check publishes nothing and cancels nothing: the
  // displayed generation remains the tracked one.
  CHECK(ota::panel_offer_generation() == gen_still,
        "failed check leaves tracked generation unchanged");
  CHECK(ota::consume_offer(ota::panel_offer_generation()).generation ==
            gen_still,
        "tracked generation still consumable after failed check");
}

// ------------------------------------------------------- Stage A (review r3)
// A2: the browser handler's failure tail now destroys the Session
// (ScopedSession::destroy - abort, destructor, link hold) before
// releasing the permit. The pre-fix order (abort, release, scope-exit
// destructor) put sem_give before link_release; that exact replication
// failed before the fix and this production-adapter form passes now.
void test_a2_scoped_session_cleanup_order() {
  fake::reset();
  fake::set_current_task(1);
  CHECK(ota::claim_write_lock(), "upload claims the permit");
  {
    ota::ScopedSession session(512);
    const std::vector<uint8_t> image = make_image("0.1.57", 512);
    (void)session->write(image.data(), image.size());
    session.destroy();
    ota::release_write_lock();
  }
  const int link_at = fake::index_of("link_release");
  // The permit's creation seed-give is also a sem_give; the release that
  // matters is the one after the link cleanup.
  int give_at = -1;
  for (size_t i = link_at >= 0 ? static_cast<size_t>(link_at) : 0;
       i < fake::log().size(); ++i) {
    if (fake::log()[i] == "sem_give") {
      give_at = static_cast<int>(i);
      break;
    }
  }
  CHECK(link_at >= 0 && give_at > link_at,
        "link cleanup precedes permit release");
  CHECK(fake::log_contains("ota_abort"), "destroy aborted the open session");
  CHECK(fake::semaphore_violations() == 0, "no violations");
  fake::set_current_task(2);
  CHECK(ota::claim_write_lock(), "permit claimable after scoped cleanup");
  ota::release_write_lock();
}

// A3: pull_task's unique_ptr<PullRequest> is still alive when it calls
// vTaskDelete(nullptr), which never runs destructors - the request's
// strings leak on every pull. Two identical failing pulls must leave
// the live-allocation count unchanged (log entries are identical, so
// they cancel out of the delta).
int run_one_failing_pull() {
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  fake::set_current_task(1);
  const std::string wrong_sha = sha256_hex(std::vector<uint8_t>{1, 2, 3});
  if (!ota::start_pull(kReleaseUrl, wrong_sha, image.size(), "v0.1.57")) {
    return -1;
  }
  fake::run_last_task(2);
  return fake::live_allocations();
}

void test_a3_pull_request_not_leaked() {
  fake::reset();
  fake::set_current_task(1);
  const int after_first = run_one_failing_pull();
  CHECK(after_first > 0, "first failing pull ran");
  fake::reset();  // clears the (identical) log; permit state reset too
  const int after_second = run_one_failing_pull();
  CHECK(after_second == after_first,
        "second identical pull leaks no request allocations");
}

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

// ------------------------------------------------------------------ Stage 3
// Exact release URL: a verified pull connects only to the one URL the
// published tag+asset imply under the configured (official) repository -
// not merely "somewhere on github.com".
void test_exact_url_required_for_verified_pull() {
  fake::reset();
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  const std::string sha = sha256_hex(image);
  const ota::PullResult wrong_asset = ota::pull_from_url(
      "https://github.com/a9650615/esp32-rlcd-standalone/releases/download/"
      "v0.1.57/something-else.bin",
      sha, image.size(), "v0.1.57");
  CHECK(wrong_asset != ota::PullResult::Armed, "wrong asset path refused");
  CHECK(!fake::log_contains("http_init"), "wrong asset: never connected");
  const ota::PullResult wrong_repo = ota::pull_from_url(
      "https://github.com/someone/esp32-rlcd-standalone/releases/download/"
      "v0.1.57/layout_carousel-0.1.57.bin",
      sha, image.size(), "v0.1.57");
  CHECK(wrong_repo != ota::PullResult::Armed, "wrong repository refused");
  CHECK(!fake::log_contains("http_init"), "wrong repo: never connected");
  fake::script_hops({ok_hop(image)});
  const ota::PullResult exact =
      ota::pull_from_url(kReleaseUrl, sha, image.size(), "v0.1.57");
  CHECK(exact == ota::PullResult::Armed, "exact release URL installs");
}

// Fresh client per hop: each redirect hop gets its own HTTP client (its
// own TLS session), cleaned up before the next is created, instead of
// retargeting one client across hosts.
void test_fresh_client_per_redirect_hop() {
  fake::reset();
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::Hop redirect;
  redirect.status = 302;
  redirect.headers = {{"Location",
                       "https://release-assets.githubusercontent.com/obj/1"}};
  fake::script_hops({redirect, ok_hop(image)});
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result == ota::PullResult::Armed, "redirected verified pull arms");
  CHECK(fake::log_count("http_init:") == 2, "one client created per hop");
  int first_init = -1;
  int cleanup_at = -1;
  int second_init = -1;
  int seen_inits = 0;
  const auto& entries = fake::log();
  for (size_t i = 0; i < entries.size(); ++i) {
    if (entries[i].rfind("http_init:", 0) == 0) {
      if (++seen_inits == 1) first_init = static_cast<int>(i);
      if (seen_inits == 2) second_init = static_cast<int>(i);
    }
    if (entries[i] == "http_cleanup" && cleanup_at < 0) {
      cleanup_at = static_cast<int>(i);
    }
  }
  CHECK(first_init >= 0 && cleanup_at > first_init && second_init > cleanup_at,
        "first hop client cleaned up before the second is created");
  CHECK(!fake::log_contains("http_set_url"),
        "no set_url retargeting of a reused client");
}

// Zero-length body on a verified pull: refused before a Session (and its
// link hold) exists, let alone an erase.
void test_zero_length_verified_refused_early() {
  fake::reset();
  fake::Hop empty;
  empty.status = 200;
  empty.content_length = 0;
  fake::script_hops({empty});
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result == ota::PullResult::ChecksumMismatch,
        "zero-length verified body refused as mismatch");
  CHECK(!fake::log_contains("link_hold"),
        "refused before Session construction");
  CHECK(!fake::log_contains("ota_begin:"), "nothing erased");
}

// A complete chunked body (no Content-Length) is a legitimate download and
// must still install when size+digest match.
void test_chunked_complete_download_ok() {
  fake::reset();
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::Hop chunked = ok_hop(image);
  chunked.content_length = -1;
  fake::script_hops({chunked});
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result == ota::PullResult::Armed, "complete chunked body installs");
}

// C-1 fingerprint, image side: an image built for a different flash-size
// class than this device has is refused before the slot is erased, even
// with matching size/digest/tag.
void test_flash_class_mismatch_refused_before_erase() {
  fake::reset();
  std::vector<uint8_t> image = make_image("0.1.57", 512);
  image[3] = 0x2F;  // spi_size nibble 2 = 4 MiB class; device has 16 MiB
  fake::script_hops({ok_hop(image)});
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result == ota::PullResult::ImageRejected,
        "flash-class mismatch rejected as wrong image");
  CHECK(!fake::log_contains("ota_begin:"), "slot not erased on mismatch");
  CHECK(fake::armed_slot().empty(), "slot not armed on mismatch");
}

// C-1 fingerprint, device side: a device that does not measure as the
// target configuration (here: no PSRAM) is refused before connecting.
void test_psramless_device_refused_before_connect() {
  fake::reset();
  fake::set_psram_bytes(0);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  const ota::PullResult result = ota::pull_from_url(
      kReleaseUrl, sha256_hex(image), image.size(), "v0.1.57");
  CHECK(result != ota::PullResult::Armed, "PSRAM-less device refused");
  CHECK(!fake::log_contains("http_init"), "refused before connecting");
}

// Release JSON field presence: missing/mistyped trust fields must leave
// the release unverified (never offered), driven through the real
// check_latest_release() against scripted responses.
std::string release_json(const std::string& asset_extra_fields) {
  return std::string(
             "{\"tag_name\":\"v0.1.57\",\"draft\":false,"
             "\"prerelease\":false,\"body\":null,\"assets\":[{\"name\":"
             "\"layout_carousel-0.1.57.bin\",\"browser_download_url\":"
             "\"https://github.com/a9650615/esp32-rlcd-standalone/releases/"
             "download/v0.1.57/layout_carousel-0.1.57.bin\"") +
         asset_extra_fields + "}]}";
}

void script_release(const std::string& json) {
  fake::Hop hop;
  hop.status = 200;
  hop.body.assign(json.begin(), json.end());
  hop.content_length = static_cast<int64_t>(json.size());
  fake::script_hops({hop});
}

void test_release_json_field_gates() {
  const std::string sha(64, 'a');
  fake::reset();
  script_release(release_json(",\"size\":512,\"digest\":\"sha256:" + sha + "\""));
  ota::ReleaseInfo info = ota::check_latest_release();
  CHECK(info.ok && info.verified && info.update_available,
        "complete metadata verifies and offers");

  fake::reset();
  script_release(release_json(",\"size\":512"));  // no digest field
  info = ota::check_latest_release();
  CHECK(info.ok && !info.verified && !info.update_available,
        "missing digest field: reported, never offered");

  fake::reset();
  script_release(release_json(",\"digest\":\"sha256:" + sha + "\""));  // no size
  info = ota::check_latest_release();
  CHECK(info.ok && !info.verified, "missing size field: not verified");

  fake::reset();
  script_release(release_json(",\"size\":\"512\",\"digest\":\"sha256:" + sha +
                               "\""));
  info = ota::check_latest_release();
  CHECK(info.ok && !info.verified, "string-typed size: not verified");

  fake::reset();
  script_release(release_json(",\"size\":512.5,\"digest\":\"sha256:" + sha +
                               "\""));
  info = ota::check_latest_release();
  CHECK(info.ok && !info.verified, "fractional size: not verified");

  fake::reset();
  // URL under the right repo prefix but not the exact tag/asset path.
  std::string wrong_url = release_json(",\"size\":512,\"digest\":\"sha256:" +
                                       sha + "\"");
  const std::string needle = "v0.1.57/layout_carousel-0.1.57.bin";
  wrong_url.replace(wrong_url.find(needle), needle.size(),
                    "v0.1.56/layout_carousel-0.1.56.bin");
  script_release(wrong_url);
  info = ota::check_latest_release();
  CHECK(info.ok && !info.verified,
        "URL not exact for the tag: not verified");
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
  test_partition_profile_exactness();
  test_capacity_profile_exactness();
  test_form_field_presence_by_name();
  test_generation_field_single_complete_decimal();
  test_portal_form_adapter_chain();
  test_panel_tracker_leave_and_failure();
  test_a2_scoped_session_cleanup_order();
  test_a3_pull_request_not_leaked();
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
  test_exact_url_required_for_verified_pull();
  test_fresh_client_per_redirect_hop();
  test_zero_length_verified_refused_early();
  test_chunked_complete_download_ok();
  test_flash_class_mismatch_refused_before_erase();
  test_psramless_device_refused_before_connect();
  test_release_json_field_gates();
  test_schedule_restart_fallbacks();
  std::printf("ota_engine: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
