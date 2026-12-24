/* The account store: a round trip, the two older formats and a damaged file,
 * all inside one fresh temporary directory. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"
#include "gateway_test.h"

#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define SALT_HEX "000102030405060708090a0b0c0d0e0f"
#define HASH_HEX "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"

static char directory[PATH_MAX];
static char store[PATH_MAX + 16];

static void init_gateway(aula_gateway *gateway) {
  aula_gateway_config config;
  (void)memset(&config, 0, sizeof(config));
  config.account_store_path = store;
  aula_gateway_init(gateway, &config);
}

static void write_store(const char *text) {
  FILE *file = fopen(store, "w");
  GATEWAY_CHECK(file != NULL);
  if (file == NULL) return;
  GATEWAY_CHECK(fputs(text, file) >= 0);
  GATEWAY_CHECK(fclose(file) == 0);
  GATEWAY_CHECK(chmod(store, 0600) == 0);
}

static void test_missing_store_is_an_empty_gateway(void) {
  static aula_gateway gateway;
  init_gateway(&gateway);
  GATEWAY_CHECK(aula_gateway_load_account(&gateway));
  GATEWAY_CHECK(aula_gateway_account_count(&gateway) == 0U);
}

static void test_round_trip(void) {
  static aula_gateway written;
  static aula_gateway loaded;
  aula_gateway_account *account = &written.accounts[0];
  aula_gateway_safe_reference *entry;
  struct stat details;
  init_gateway(&written);
  account->configured = 1;
  account->role = AULA_GATEWAY_ROLE_ADMIN;
  (void)snprintf(account->username, sizeof(account->username), "admin");
  (void)memset(account->salt, 7, sizeof(account->salt));
  (void)memset(account->password_hash, 9, sizeof(account->password_hash));
  written.account_revision = 5U;
  written.directory_revision = 3U;
  written.bootstrap_disabled = 1;
  entry = &written.directory[0];
  entry->used = 1;
  (void)snprintf(entry->id, sizeof(entry->id), "room-1");
  (void)snprintf(entry->name, sizeof(entry->name), "H\xc3\xb6rsaal 1");
  (void)snprintf(entry->meeting_id, sizeof(entry->meeting_id), "123456789");
  (void)snprintf(entry->profile, sizeof(entry->profile), "zoom_direct");
  (void)snprintf(entry->default_layout, sizeof(entry->default_layout), "gallery");
  written.recents[0] = *entry;
  GATEWAY_CHECK(aula_gateway_store_account(&written) == AULA_GATEWAY_STORE_DURABLE);
  GATEWAY_CHECK(stat(store, &details) == 0 && (details.st_mode & 0777) == 0600);
  init_gateway(&loaded);
  GATEWAY_CHECK(aula_gateway_load_account(&loaded));
  GATEWAY_CHECK(loaded.account_revision == 5U && loaded.directory_revision == 3U);
  GATEWAY_CHECK(loaded.bootstrap_disabled);
  GATEWAY_CHECK(strcmp(loaded.accounts[0].username, "admin") == 0 &&
                loaded.accounts[0].role == AULA_GATEWAY_ROLE_ADMIN);
  GATEWAY_CHECK(memcmp(loaded.accounts[0].salt, account->salt, sizeof(account->salt)) == 0);
  GATEWAY_CHECK(memcmp(loaded.accounts[0].password_hash, account->password_hash,
                       sizeof(account->password_hash)) == 0);
  GATEWAY_CHECK(strcmp(loaded.directory[0].name, "H\xc3\xb6rsaal 1") == 0);
  GATEWAY_CHECK(strcmp(loaded.recents[0].id, "room-1") == 0);
}

/* A power cut can leave the temporary file behind. The next save replaces it. */
static void test_leftover_of_an_interrupted_save_is_replaced(void) {
  static aula_gateway gateway;
  char pending[PATH_MAX + 32];
  char target[PATH_MAX + 32];
  FILE *file;
  write_store("{\"revision\":1,\"username\":\"admin\",\"role\":3,\"bootstrap_disabled\":true,"
              "\"salt\":\"" SALT_HEX "\",\"password_hash\":\"" HASH_HEX "\"}");
  init_gateway(&gateway);
  GATEWAY_CHECK(aula_gateway_load_account(&gateway));
  (void)snprintf(pending, sizeof(pending), "%s/.account.json.pending", directory);
  (void)snprintf(target, sizeof(target), "%s/target", directory);
  file = fopen(pending, "w");
  GATEWAY_CHECK(file != NULL && fputs("half a sto", file) >= 0 && fclose(file) == 0);
  GATEWAY_CHECK(aula_gateway_store_account(&gateway) == AULA_GATEWAY_STORE_DURABLE);
  GATEWAY_CHECK(access(pending, F_OK) != 0);
  /* A link in its place is replaced, too, and never followed. */
  GATEWAY_CHECK(symlink(target, pending) == 0);
  GATEWAY_CHECK(aula_gateway_store_account(&gateway) == AULA_GATEWAY_STORE_DURABLE);
  GATEWAY_CHECK(access(target, F_OK) != 0);
  init_gateway(&gateway);
  GATEWAY_CHECK(aula_gateway_load_account(&gateway));
}

static void test_older_formats_are_migrated(void) {
  static const char *const older[] = {
      "{\"revision\":1,\"username\":\"admin\",\"role\":3,\"bootstrap_disabled\":true,"
      "\"salt\":\"" SALT_HEX "\",\"password_hash\":\"" HASH_HEX "\"}",
      "{\"revision\":2,\"account_revision\":4,\"bootstrap_disabled\":true,\"accounts\":"
      "[{\"username\":\"admin\",\"role\":3,\"salt\":\"" SALT_HEX "\","
      "\"password_hash\":\"" HASH_HEX "\"}]}"};
  static aula_gateway gateway;
  static aula_gateway migrated;
  size_t index;
  for (index = 0U; index < 2U; ++index) {
    write_store(older[index]);
    init_gateway(&gateway);
    GATEWAY_CHECK(aula_gateway_load_account(&gateway));
    GATEWAY_CHECK(aula_gateway_admin_count(&gateway) == 1U);
    GATEWAY_CHECK(gateway.account_revision == (index == 0U ? 1U : 4U));
    GATEWAY_CHECK(gateway.accounts[0].salt[15] == 15U);
    /* The next save writes the current format, which loads again. */
    GATEWAY_CHECK(aula_gateway_store_account(&gateway) == AULA_GATEWAY_STORE_DURABLE);
    init_gateway(&migrated);
    GATEWAY_CHECK(aula_gateway_load_account(&migrated));
    GATEWAY_CHECK(migrated.account_revision == gateway.account_revision);
  }
}

static void test_damaged_stores_are_refused(void) {
  static const char *const damaged[] = {
      "", "{\"revision\":3", "[]", "{\"revision\":9}",
      "{\"revision\":2,\"account_revision\":1,\"bootstrap_disabled\":true,\"accounts\":[]}"};
  static aula_gateway gateway;
  size_t index;
  for (index = 0U; index < sizeof(damaged) / sizeof(damaged[0]); ++index) {
    write_store(damaged[index]);
    init_gateway(&gateway);
    GATEWAY_CHECK(!aula_gateway_load_account(&gateway));
    GATEWAY_CHECK(aula_gateway_account_count(&gateway) == 0U);
  }
}

int main(void) {
  /* The store refuses symlinked parents, so resolve TMPDIR first. */
  const char *base = getenv("TMPDIR");
  char created[512];
  (void)snprintf(created, sizeof(created), "%s/aula-store-XXXXXX",
                 base == NULL || *base == '\0' ? "/tmp" : base);
  if (mkdtemp(created) == NULL || realpath(created, directory) == NULL) return 1;
  (void)snprintf(store, sizeof(store), "%s/account.json", directory);
  test_missing_store_is_an_empty_gateway();
  test_round_trip();
  test_leftover_of_an_interrupted_save_is_replaced();
  test_older_formats_are_migrated();
  test_damaged_stores_are_refused();
  /* Only the one file written above, in the directory made above. */
  GATEWAY_CHECK(unlink(store) == 0 && rmdir(directory) == 0);
  return gateway_test_result("test_gateway_store");
}
