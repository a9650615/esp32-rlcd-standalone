// OTA engine harness tests: the real ota_session / ota_pull / ota_release /
// ota_offer code running against the fake ESP-IDF layer in stub_esp.cpp.
// Everything here is synthetic: scripted HTTP responses, a fake partition
// table, a fake clock. No device, no network, no secrets.
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <mbedtls/sha256.h>

#include "fake_esp.hpp"
#include "ota_confirm.hpp"
#include "ota_image.hpp"
#include "ota_offer.hpp"
#include "ota_pull.hpp"
#include "ota_push_outcome.hpp"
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

void test_physical_capacity_and_selected_slots() {
  const auto image = make_image("0.1.57", 512);
  const auto download = [&] {
    fake::script_hops({ok_hop(image)});
    return ota::pull_from_url(kReleaseUrl, sha256_hex(image), image.size(),
                              "v0.1.57");
  };
  fake::reset();
  fake::set_physical_flash_bytes(8u << 20);
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("http_init"),
        "physical 8 MiB flash refused despite 16 MiB image configuration");
  fake::reset();
  fake::set_physical_flash_bytes(0);
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("http_init"),
        "a failed physical flash capacity read refuses verified OTA");
  fake::reset();
  fake::set_psram_chip_bytes((8u << 20) - 1);
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("http_init"),
        "PSRAM chip must report exactly 8 MiB even if heap reports 8 MiB");
  fake::reset();
  fake::set_running_slot("storage");
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("http_init"),
        "running partition must be a verified application table entry");
  fake::reset();
  fake::override_next_slot("ota_0");
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("http_init"),
        "even a valid table entry cannot be used to erase the running app");
  fake::reset();
  fake::override_next_slot("storage", 1);
  CHECK(download() != ota::PullResult::Armed &&
            !fake::log_contains("ota_begin:"),
        "destination must still be a verified OTA slot at the erase boundary");
  fake::reset();
  fake::set_running_slot("factory");
  fake::set_psram_heap_bytes(6u << 20);
  CHECK(download() == ota::PullResult::Armed && fake::armed_slot() == "ota_0",
        "an 8 MiB chip with a smaller heap can update from factory to ota_0");
  fake::reset();
  fake::set_running_slot("ota_1");
  CHECK(download() == ota::PullResult::Armed && fake::armed_slot() == "ota_0",
        "ota_1 can update to ota_0");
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

uint64_t finish_offer(ota::Offer offer) {
  const uint64_t epoch = ota::begin_check();
  CHECK(ota::complete_check(epoch, "Found an update", std::move(offer)),
        "latest check can publish");
  return epoch;
}

std::string portal_form(uint64_t generation) {
  return "pw=x&gen=" + std::to_string(generation);
}

ota::ReleaseInfo available_release() {
  ota::ReleaseInfo release;
  release.ok = release.verified = release.update_available = true;
  release.version = "v0.1.57";
  release.firmware_url = kReleaseUrl;
  release.message = "Found 0.1.57";
  return release;
}

void test_portal_form_adapter_chain() {
  fake::reset();
  const auto response = ota::check_portal_offer(&available_release);
  const uint64_t gen = response.offer_generation;
  CHECK(gen != 0 && response.status == "Found 0.1.57",
        "portal status and form come from its own request");
  const std::string body = portal_form(gen);
  const std::string duplicate = body + "&gen=" + std::to_string(gen);
  CHECK(ota::consume_portal_offer(duplicate).generation == 0,
        "duplicate form field is refused");
  CHECK(ota::consume_portal_offer(body).generation == gen,
        "the genuine form still consumes");
  CHECK(ota::consume_portal_offer(body).generation == 0, "form is one-time");
}

void test_portal_response_cannot_supersede_a_newer_check() {
  // Simulate a panel trigger and completion during the portal HTTPS call.
  static uint64_t panel_epoch;
  for (const auto query : {
           +[] {
             panel_epoch = finish_offer(make_offer("v0.1.58"));
             return available_release();
           },
           +[] {
             panel_epoch = finish_offer(make_offer("v0.1.58"));
             ota::ReleaseInfo up_to_date;
             up_to_date.ok = true;
             return up_to_date;
           },
           +[] {
             panel_epoch = finish_offer(make_offer("v0.1.58"));
             return ota::ReleaseInfo{};
           },
       }) {
    fake::reset();
    const auto response = ota::check_portal_offer(query);
    CHECK(response.offer_generation == 0,
          "a superseded HTTP check cannot return an install form");
    CHECK(ota::consume_offer(panel_epoch).tag == "v0.1.58",
          "slow HTTP result preserves the later panel offer");
  }
}

void test_panel_leave_and_pending_check() {
  fake::reset();
  const uint64_t left = ota::begin_check();
  ota::cancel_check(left);  // KEY-long before the task replies.
  CHECK(!ota::complete_release_check(left, available_release(), true),
        "leaving cancels a check still in flight");
  CHECK(!ota::read_check(left) && ota::consume_offer(left).generation == 0,
        "a late answer cannot come back after leaving");

  const uint64_t panel = finish_offer(make_offer("v0.1.57"));
  const auto portal = ota::check_portal_offer(&available_release);
  ota::cancel_check(panel);
  CHECK(portal.offer_generation != 0 &&
            ota::consume_portal_offer(portal_form(portal.offer_generation)).generation
                == portal.offer_generation,
        "leaving a superseded panel does not revoke the portal form");

  const uint64_t own = finish_offer(make_offer("v0.1.57"));
  ota::cancel_check(own);
  CHECK(!ota::read_check(own) && ota::consume_offer(own).generation == 0,
        "leaving also revokes the offer this panel already published");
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
  const uint64_t gen_a = finish_offer(make_offer("v0.1.57"));
  const uint64_t gen_b = finish_offer(make_offer("v0.1.58"));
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
  const uint64_t gen_panel = finish_offer(make_offer("v0.1.57"));
  const uint64_t gen_portal = finish_offer(make_offer("v0.1.58"));
  CHECK(ota::consume_offer(gen_panel).generation == 0,
        "panel cannot install the portal's newer offer");
  const ota::Offer portal = ota::consume_offer(gen_portal);
  CHECK(portal.tag == "v0.1.58", "portal offer intact for its own page");
}

void test_trigger_order_and_atomic_completion() {
  fake::reset();
  const uint64_t old_offer = finish_offer(make_offer("v0.1.57"));
  const uint64_t first = ota::begin_check();
  CHECK(!ota::read_check(old_offer) && ota::consume_offer(old_offer).generation == 0,
        "starting a check retires the previous offer before any network work");
  const uint64_t second = ota::begin_check();
  CHECK(first < second && !ota::complete_release_check(first, available_release(), true),
        "first check cannot publish if second has triggered but not finished");
  const auto pending = ota::read_check(second);
  CHECK(pending && pending->pending && pending->offer_generation == 0,
        "pending epoch has no offer");
  auto release = available_release();
  release.notes = "Release notes";
  CHECK(ota::complete_release_check(second, release, true), "later check finishes");
  const auto result = ota::read_check(second);
  CHECK(result && !result->pending && result->offer_generation == second &&
            result->status == "Found 0.1.57 - Release notes",
        "panel status and token are from the same completed epoch");
  CHECK(!ota::complete_check(first, "Network failed") &&
            !ota::complete_check(second, "Duplicate completion"),
        "late failure and duplicate completion cannot revoke the offer");
  ota::cancel_check(0);
  CHECK(ota::consume_offer(0).generation == 0, "zero is never a wildcard");
  CHECK(ota::consume_offer(second).generation == second,
        "exact consume still succeeds");
}

void test_offer_expiry() {
  fake::reset();
  fake::set_now_us(3'000'000);
  const uint64_t gen = finish_offer(make_offer("v0.1.57"));
  fake::set_now_us(3'000'000 + ota::kOfferTtlMs * 1000 + 1000);
  CHECK(ota::consume_offer(gen).generation == 0, "expired offer refused");
  CHECK(ota::consume_offer(0).generation == 0,
        "expired offer not consumable as 'current' either");
}

void test_stale_form_gen_cannot_start_pull() {
  fake::reset();
  fake::set_current_task(1);
  fake::set_now_us(4'000'000);
  const uint64_t gen_old = finish_offer(make_offer("v0.1.57"));
  const uint64_t gen_new = finish_offer(make_offer("v0.1.58"));
  // A stale portal page submits the old generation: the handler's consume
  // finds nothing, so no pull may start.
  const ota::Offer stale = ota::consume_portal_offer(portal_form(gen_old));
  if (stale.generation != 0) {
    ota::start_pull(stale.url, stale.sha256_hex, stale.size, stale.tag);
  }
  CHECK(!fake::log_contains("http_init"),
        "stale form generation starts no download");
  // The current page's generation still installs, through the real pull.
  const ota::Offer current = ota::consume_portal_offer(portal_form(gen_new));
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

// An explicit pull from sleep whose wait for the link times out must not
// fire a request at a dead stack: no connection attempt, nothing armed,
// the link demand and the write permit both released for the next attempt.
void test_pull_without_network_releases_and_never_connects() {
  fake::reset();
  fake::set_current_task(1);
  fake::set_wait_online(false);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  fake::script_hops({ok_hop(image)});
  CHECK(ota::start_pull("https://example.com/fw.bin"), "manual pull starts");
  fake::run_last_task(2);  // pull task
  CHECK(fake::log_contains("wait_online"), "pull waited for the link first");
  CHECK(!fake::log_contains("http_init"),
        "no network: the download is never attempted");
  CHECK(fake::armed_slot().empty(), "no network: nothing armed");
  CHECK(fake::log_count("link_release") >= 1,
        "no network: the link demand is released");
  CHECK(fake::semaphore_violations() == 0, "no semaphore violations");
  fake::set_current_task(1);
  CHECK(ota::claim_write_lock(),
        "no network: write permit free for the next attempt");
  ota::release_write_lock();
}

// An active transfer renews its link demand as bytes arrive, so the idle
// lapse bound a stalled transfer dies by can never cut a transfer that is
// still moving: every accepted chunk re-asserts the hold.
void test_session_write_renews_link_hold() {
  fake::reset();
  fake::set_current_task(1);
  const std::vector<uint8_t> image = make_image("0.1.57", 512);
  {
    ota::Session session(0);
    const int after_ctor = fake::log_count("link_hold");
    CHECK(after_ctor >= 1, "session takes the link hold at construction");
    CHECK(session.write(image.data(), 100) == ESP_OK, "first chunk accepted");
    CHECK(fake::log_count("link_hold") == after_ctor + 1,
          "first chunk renews the link hold");
    CHECK(session.write(image.data() + 100, image.size() - 100) == ESP_OK,
          "remaining image accepted");
    CHECK(fake::log_count("link_hold") == after_ctor + 2,
          "second chunk renews the link hold again");
  }
  CHECK(fake::log_contains("link_release"),
        "session destruction releases the link hold");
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

// --- Panel confirmation (ota_confirm) -------------------------------------
// The fake binary semaphore's timed take is a poll: it returns at once when
// no answer has been given, so the confirm wait advances in simulated
// 100 ms slices driven by the peer-alive probe below. Answering and peer
// loss are scripted by probe call count, deterministically, one thread.

struct PromptEntry {
  bool showing;
  std::string peer;
  std::string version;
  uint32_t remaining_s;
  uint32_t request;
};
std::vector<PromptEntry> g_prompt_entries;

void recording_prompt(bool showing, const std::string& peer,
                      const std::string& version, uint32_t remaining_s,
                      uint32_t request) {
  g_prompt_entries.push_back({showing, peer, version, remaining_s, request});
}

struct AliveCtx {
  int calls = 0;
  int flip_at = -1;    // peer reported gone from this call on
  int answer_at = -1;  // answer_confirm(answer_value) on this call
  bool answer_value = true;
  // Answers for this request instead of the one on the prompt, when nonzero.
  uint32_t answer_request = 0;
  bool then_opposite = false;  // the other button right behind it
  int clock_jump_at = -1;  // set the fake clock on this call
  int64_t clock_jump_to_us = 0;
};

bool alive_probe(void* ctx) {
  auto* c = static_cast<AliveCtx*>(ctx);
  ++c->calls;
  if (c->clock_jump_at >= 0 && c->calls == c->clock_jump_at) {
    fake::set_now_us(c->clock_jump_to_us);
  }
  if (c->answer_at >= 0 && c->calls == c->answer_at) {
    const uint32_t request = c->answer_request != 0
                                 ? c->answer_request
                                 : g_prompt_entries.back().request;
    ota::answer_confirm(request, c->answer_value);
    if (c->then_opposite) ota::answer_confirm(request, !c->answer_value);
  }
  return c->flip_at < 0 || c->calls < c->flip_at;
}

void reset_confirm_test() {
  fake::reset();
  g_prompt_entries.clear();
  ota::set_confirm_prompt_handler(&recording_prompt);
}

int prompt_shows() {
  int n = 0;
  for (const auto& e : g_prompt_entries) {
    if (e.showing) ++n;
  }
  return n;
}

int prompt_hides() {
  int n = 0;
  for (const auto& e : g_prompt_entries) {
    if (!e.showing) ++n;
  }
  return n;
}

// Hardware failure this pins: a push whose prompt was published exactly once
// (and, on the device, never seen). The wait must re-publish the prompt with
// a decreasing countdown while pending, so the panel state is re-asserted
// every second and any overwritten/coalesced publish self-heals.
void test_confirm_republishes_prompt_with_countdown() {
  reset_confirm_test();
  AliveCtx ctx;
  ctx.answer_at = 25;  // ~2.5 s of simulated wait
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 300'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::Accepted, "press at the prompt accepts");
  CHECK(prompt_shows() >= 3, "prompt re-published at each second while pending");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once at the end");
  CHECK(!ota::confirm_pending(), "nothing pending after the answer");
  if (g_prompt_entries.size() >= 3) {
    CHECK(g_prompt_entries[0].remaining_s == 300, "countdown starts at the full window");
    CHECK(g_prompt_entries[1].remaining_s == 299, "countdown ticks down");
    CHECK(g_prompt_entries[2].remaining_s == 298, "countdown ticks down again");
    CHECK(g_prompt_entries[0].peer == "192.0.2.10" &&
              g_prompt_entries[0].version == "0.1.63",
          "prompt carries peer and the image's own version");
  }
  CHECK(fake::semaphore_violations() == 0, "no semaphore violations");
}

// A peer that goes away mid-wait must cancel the wait at once (releasing the
// caller to clean up) instead of parking the HTTP handler for the full
// 300 s and then responding into a dead socket.
void test_confirm_disconnect_cancels_wait() {
  reset_confirm_test();
  AliveCtx ctx;
  ctx.flip_at = 5;  // peer gone ~0.5 s in, of a 300 s window
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 300'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::Disconnected,
        "peer loss cancels the wait as Disconnected");
  CHECK(ctx.calls <= 6, "wait stops at peer loss, not at the 300 s timeout");
  CHECK(prompt_shows() == 1, "prompt shown once before the loss");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once on disconnect");
  CHECK(!ota::confirm_pending(), "nothing pending after disconnect");
  CHECK(fake::semaphore_violations() == 0, "no semaphore violations");
}

void test_confirm_timeout_hides_prompt_once() {
  reset_confirm_test();
  AliveCtx ctx;  // peer stays, nobody answers
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 2'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::TimedOut, "unanswered prompt times out");
  CHECK(prompt_shows() == 2, "prompt shown at entry and re-published at 1 s");
  CHECK(g_prompt_entries.size() >= 2 &&
            g_prompt_entries[0].remaining_s == 2 &&
            g_prompt_entries[1].remaining_s == 1,
        "countdown reaches the last second before timing out");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once on timeout");
  CHECK(!ota::confirm_pending(), "nothing pending after the timeout");
}

// The 300 s window must be measured on elapsed monotonic time, not by
// counting 100 ms slices: if the wait's takes return late (or the clock
// simply advances underneath it), slice-counting stretches the deadline
// far beyond 300 s - the field failure where a refusal was still not
// answered at 420 s. Jump the fake clock to just inside the deadline on
// the third probe: an elapsed-time wait times out within a few more
// slices; a slice-counting one needs all 3000.
void test_confirm_timeout_uses_elapsed_time_not_slice_count() {
  reset_confirm_test();
  AliveCtx ctx;
  ctx.clock_jump_at = 3;
  ctx.clock_jump_to_us = 299'500'000;  // 299.5 s into a 300 s window
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 300'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::TimedOut,
        "window ends on elapsed time, roughly on time");
  CHECK(ctx.calls < 100,
        "timeout follows elapsed time, not 3000 counted slices");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once on timeout");
  CHECK(!ota::confirm_pending(), "nothing pending after timeout");
}

// The window is measured on esp_timer, not on FreeRTOS ticks. A guard on the
// choice of clock only: the fake take returns while the tick is frozen, which
// a real one cannot, and IDF makes up the ticks slept through on every wake.
// This was not the cause of the unanswered 300 s pushes - see
// radio_stays_up_long_enough_to_deliver_a_push_refusal for that. flip_at
// bounds the probe calls so a tick-bound wait ends instead of looping forever.
void test_confirm_timeout_uses_wall_clock_when_ticks_stall() {
  reset_confirm_test();
  fake::set_tick_frozen(true);
  AliveCtx ctx;
  ctx.flip_at = 1000;
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 2'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::TimedOut,
        "window ends on the wall clock even when ticks stall");
  CHECK(ctx.calls < 100,
        "timeout follows the wall clock, not the frozen tick counter");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once on wall timeout");
  CHECK(!ota::confirm_pending(), "nothing pending after wall timeout");
}

void test_confirm_reject_path() {
  reset_confirm_test();
  AliveCtx ctx;
  ctx.answer_at = 3;
  ctx.answer_value = false;
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 300'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::Rejected, "KEY at the prompt rejects");
  CHECK(prompt_hides() == 1, "prompt hidden exactly once on reject");
  CHECK(!ota::confirm_pending(), "nothing pending after the reject");
}

// An answer belongs to the request it was given for, and the first one stands:
// a BOOT meant for an earlier prompt, or right behind a KEY, installs nothing.
void test_confirm_answer_is_bound_to_its_request() {
  reset_confirm_test();
  AliveCtx first;
  (void)ota::request_confirm("192.0.2.10", "0.1.63", 1'000, &alive_probe, &first);
  const uint32_t old_request = g_prompt_entries.front().request;
  CHECK(old_request != 0, "a prompt carries its request");

  reset_confirm_test();
  AliveCtx stale;
  stale.answer_at = 3;
  stale.answer_request = old_request;
  CHECK(ota::request_confirm("192.0.2.11", "0.1.64", 1'000, &alive_probe,
                             &stale) == ota::ConfirmResult::TimedOut,
        "an answer to an earlier request is not consent to this one");
  CHECK(g_prompt_entries.front().request != old_request,
        "each request is distinct");

  reset_confirm_test();
  AliveCtx both;
  both.answer_at = 3;
  both.answer_value = false;
  both.then_opposite = true;
  CHECK(ota::request_confirm("192.0.2.10", "0.1.63", 1'000, &alive_probe,
                             &both) == ota::ConfirmResult::Rejected,
        "KEY then BOOT stays a rejection");
}

// Every way out of the wait says so with the time actually waited: "300 s and
// no answer" could not be told apart from a stretched wait without it.
void test_confirm_exits_log_and_report_the_time_waited() {
  struct Case { int answer_at; bool answer; int flip_at; const char* line; };
  const Case cases[] = {{3, true, -1, "accepted after 300 ms"},
                        {3, false, -1, "rejected after 300 ms"},
                        {-1, false, 5, "connection ended after 500 ms"},
                        {-1, false, -1, "timed out unanswered after 2000 ms"}};
  for (const Case& c : cases) {
    reset_confirm_test();
    AliveCtx ctx;
    ctx.answer_at = c.answer_at;
    ctx.answer_value = c.answer;
    ctx.flip_at = c.flip_at;
    uint32_t waited_ms = 0;
    (void)ota::request_confirm("192.0.2.10", "0.1.63", 2'000, &alive_probe,
                               &ctx, &waited_ms);
    CHECK(fake::device_log_contains(c.line), c.line);
    CHECK(waited_ms > 0, "the caller learns the time waited");
  }
}

// The stretch line sat after the deadline check, so the one stretch that
// mattered - past the deadline - left the loop without printing it.
void test_confirm_logs_a_stretch_that_crosses_the_deadline() {
  reset_confirm_test();
  AliveCtx ctx;
  ctx.clock_jump_at = 3;
  ctx.clock_jump_to_us = 400'000'000;
  const ota::ConfirmResult result =
      ota::request_confirm("192.0.2.10", "0.1.63", 300'000, &alive_probe, &ctx);
  CHECK(result == ota::ConfirmResult::TimedOut, "still ends as a timeout");
  CHECK(fake::device_log_contains("confirm wait stalled"),
        "a stall past the deadline is logged");
}

// No way out of the wait may be silent: each attempts the 403, says on the log
// whether it went out, leaves a result GET /ota can return, keeps the link up
// for delivery and gives the permit back.
void test_every_unaccepted_push_answers_and_leaves_a_result() {
  struct Case {
    ota::ConfirmResult result; bool link_lost; bool send_ok;
    ota::PushOutcome outcome; const char* text;
  };
  const Case cases[] = {
      {ota::ConfirmResult::Rejected, false, true,
       ota::PushOutcome::Rejected, "last_push=rejected"},
      {ota::ConfirmResult::TimedOut, false, true,
       ota::PushOutcome::TimedOut, "last_push=timed-out"},
      {ota::ConfirmResult::Disconnected, false, false,
       ota::PushOutcome::PeerClosed, "last_push=peer-closed"},
      {ota::ConfirmResult::Disconnected, true, false,
       ota::PushOutcome::LinkLost, "last_push=link-lost"}};
  for (const Case& c : cases) {
    fake::reset();
    CHECK(ota::claim_write_lock(), "permit claimed");
    ota::hold_push_link();
    int sends = 0;
    bool permit_held_during_send = false;
    ota::finish_unaccepted_push(c.result, c.link_lost, 1234, 113,
                                [&](const char* reason) {
      ++sends;
      permit_held_during_send = !ota::claim_write_lock();
      CHECK(std::strstr(reason, "Not confirmed on the device") != nullptr,
            "the refusal names the reason");
      return c.send_ok;
    });
    CHECK(sends == 1, "every exit attempts exactly one reply");
    CHECK(permit_held_during_send, "the permit is held until the reply is out");
    const ota::PushReport report = ota::last_push();
    CHECK(report.outcome == c.outcome, c.text);
    CHECK(report.waited_ms == 1234 && report.reply_sent == c.send_ok,
          "the result keeps the time and whether the reply went out");
    const std::string text = ota::push_report_text(report, 61'000, 4);
    CHECK(text.find(c.text) != std::string::npos, "the text names the outcome");
    CHECK(text.find("uptime_s=61\n") != std::string::npos &&
              text.find("reset_reason=4\n") != std::string::npos,
          "a reboot during the wait is visible too");
    CHECK(fake::device_log_contains(c.send_ok ? "403 sent" : "403 NOT sent"),
          "the log says whether the reply went out");
    CHECK(fake::log_count("link_lapse") == 1 &&
              fake::log_count("link_release") == 0,
          "the link lapses later instead of being dropped behind the reply");
    CHECK(ota::claim_write_lock(), "permit is back");
    ota::release_write_lock();
  }
}

// Hardware failure this pins: every failure exit released the Wi-Fi hold
// (and the write permit) BEFORE sending the HTTP response, so on an idle
// radio the refusal could be queued to a link that had just powered down
// and the pusher saw 0 bytes until its own timeout. The response must go
// out while the hold and permit are still held; releases follow it.
void test_send_then_release_sends_before_releasing() {
  fake::reset();
  CHECK(ota::claim_write_lock(), "permit claimed");
  ota::hold_push_link();
  const int lapses_before = fake::log_count("link_lapse");
  const int gives_before = fake::log_count("sem_give");
  bool released_during_send = false;
  ota::send_then_release([&] {
    released_during_send =
        fake::log_count("link_lapse") > lapses_before ||
        fake::log_count("sem_give") > gives_before;
  });
  CHECK(!released_during_send,
        "response is sent while the link hold and permit are still held");
  CHECK(fake::log_count("link_lapse") == lapses_before + 1,
        "link hold set to lapse after the response");
  CHECK(fake::log_count("sem_give") == gives_before + 1,
        "write permit released after the response");
  CHECK(fake::semaphore_violations() == 0, "no semaphore violations");
}

}  // namespace

int main() {
  test_partition_profile_exactness();
  test_capacity_profile_exactness();
  test_physical_capacity_and_selected_slots();
  test_form_field_presence_by_name();
  test_generation_field_single_complete_decimal();
  test_portal_form_adapter_chain();
  test_portal_response_cannot_supersede_a_newer_check();
  test_panel_leave_and_pending_check();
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
  test_trigger_order_and_atomic_completion();
  test_offer_expiry();
  test_stale_form_gen_cannot_start_pull();
  test_exact_url_required_for_verified_pull();
  test_fresh_client_per_redirect_hop();
  test_zero_length_verified_refused_early();
  test_chunked_complete_download_ok();
  test_flash_class_mismatch_refused_before_erase();
  test_psramless_device_refused_before_connect();
  test_release_json_field_gates();
  test_pull_without_network_releases_and_never_connects();
  test_session_write_renews_link_hold();
  test_schedule_restart_fallbacks();
  test_confirm_republishes_prompt_with_countdown();
  test_confirm_disconnect_cancels_wait();
  test_confirm_timeout_hides_prompt_once();
  test_confirm_timeout_uses_elapsed_time_not_slice_count();
  test_confirm_timeout_uses_wall_clock_when_ticks_stall();
  test_confirm_reject_path();
  test_confirm_answer_is_bound_to_its_request();
  test_confirm_exits_log_and_report_the_time_waited();
  test_confirm_logs_a_stretch_that_crosses_the_deadline();
  test_every_unaccepted_push_answers_and_leaves_a_result();
  test_send_then_release_sends_before_releasing();
  std::printf("ota_engine: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
