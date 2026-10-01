/**
 * @file        unittest_conf.cc
 * @date        30 Sep 2026
 * @brief       Unit tests for concurrent use of the configuration manager
 * @see         https://github.com/nnstreamer/nnstreamer
 * @author      MyungJoo Ham <myungjoo.ham@samsung.com>
 * @bug         No known bugs
 */
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dlfcn.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <mutex>
#include <nnstreamer_conf.h>
#include <string>
#include <thread>
#include <vector>

#define STRESS_THREADS (8U)
#define STRESS_KEYS (64U)

/**
 * The configuration globals are static, so the tests observe them through the
 * GLib calls libnnstreamer makes while it touches them. On ELF the executable's
 * definitions below take precedence over libglib's. A thread that armed a hook
 * waits inside the hooked call for a second armed thread: two threads inside at
 * once means the two calls are not serialized. A test that needs a hook skips
 * itself when the hook was bypassed.
 */
#define HOOK_KEYFILE (1U << 0)
#define HOOK_LOOKUP (1U << 1)
#define HOOK_INSERT (1U << 2)
#define HOOK_LOOKUP_HOLD (1U << 3)
#define HOOK_STRFREEV_HOLD (1U << 4)
static thread_local unsigned int hook_mask = 0;
static std::mutex region_lock;
static std::condition_variable region_cond;
static int region_calls = 0;
static int region_inside = 0;
static int region_max = 0;

/**
 * A thread that armed a *_HOLD hook stops inside the hooked call at its gate
 * until the test opens the gate (or 5 s pass).
 */
#define GATE_LOOKUP (0)
#define GATE_STRFREEV (1)
static bool gate_arrived[2];
static bool gate_open[2];

/**
 * @brief Look up the next definition of a symbol, i.e., the one in libglib.
 */
static void *
_hook_next (const char *name)
{
  void *sym = dlsym (RTLD_NEXT, name);

  if (!sym)
    abort ();
  return sym;
}

/**
 * @brief Stay in the region until a second armed thread joins or 500 ms pass.
 */
static void
_region_enter (void)
{
  std::unique_lock<std::mutex> lk (region_lock);

  region_calls++;
  region_inside++;
  region_max = std::max (region_max, region_inside);
  region_cond.notify_all ();
  region_cond.wait_for (
      lk, std::chrono::milliseconds (500), [] { return region_inside >= 2; });
  region_inside--;
}

/**
 * @brief Reset the region counters.
 */
static void
_region_reset (void)
{
  std::lock_guard<std::mutex> lk (region_lock);

  region_calls = region_inside = region_max = 0;
}

/**
 * @brief Wait until an armed thread entered the region.
 */
static bool
_region_wait_entered (void)
{
  std::unique_lock<std::mutex> lk (region_lock);

  return region_cond.wait_for (
      lk, std::chrono::seconds (10), [] { return region_calls >= 1; });
}

/**
 * @brief Reset both gates.
 */
static void
_gate_reset (void)
{
  std::lock_guard<std::mutex> lk (region_lock);

  gate_arrived[GATE_LOOKUP] = gate_arrived[GATE_STRFREEV] = false;
  gate_open[GATE_LOOKUP] = gate_open[GATE_STRFREEV] = false;
}

/**
 * @brief Stop at a gate until it is opened.
 */
static void
_gate_hold (int gate)
{
  std::unique_lock<std::mutex> lk (region_lock);

  gate_arrived[gate] = true;
  region_cond.notify_all ();
  region_cond.wait_for (
      lk, std::chrono::seconds (5), [gate] { return gate_open[gate]; });
}

/**
 * @brief Wait until a thread stopped at a gate.
 */
static bool
_gate_wait_arrived (int gate)
{
  std::unique_lock<std::mutex> lk (region_lock);

  return region_cond.wait_for (
      lk, std::chrono::seconds (10), [gate] { return gate_arrived[gate]; });
}

/**
 * @brief Open a gate.
 */
static void
_gate_open (int gate)
{
  std::lock_guard<std::mutex> lk (region_lock);

  gate_open[gate] = true;
  region_cond.notify_all ();
}

/**
 * @brief Interposed g_key_file_load_from_file(), the ini read of nnsconf_loadconf().
 */
extern "C" gboolean
g_key_file_load_from_file (
    GKeyFile *key_file, const gchar *file, GKeyFileFlags flags, GError **error)
{
  static auto real = (gboolean (*) (GKeyFile *, const gchar *, GKeyFileFlags,
      GError **)) _hook_next ("g_key_file_load_from_file");

  if (hook_mask & HOOK_KEYFILE)
    _region_enter ();
  return real (key_file, file, flags, error);
}

/**
 * @brief Interposed g_hash_table_lookup(), the custom value cache lookup.
 */
extern "C" gpointer
g_hash_table_lookup (GHashTable *hash_table, gconstpointer key)
{
  static auto real = (gpointer (*) (GHashTable *, gconstpointer)) _hook_next (
      "g_hash_table_lookup");

  if (hook_mask & HOOK_LOOKUP)
    _region_enter ();
  if (hook_mask & HOOK_LOOKUP_HOLD)
    _gate_hold (GATE_LOOKUP);
  return real (hash_table, key);
}

/**
 * @brief Interposed g_hash_table_insert(), the custom value cache insertion.
 */
extern "C" gboolean
g_hash_table_insert (GHashTable *hash_table, gpointer key, gpointer value)
{
  static auto real = (gboolean (*) (GHashTable *, gpointer, gpointer)) _hook_next (
      "g_hash_table_insert");

  if (hook_mask & HOOK_INSERT)
    _region_enter ();
  return real (hash_table, key, value);
}

/**
 * @brief Interposed g_strfreev(), first called by a forced reload after it
 *        has freed the path of the ini file.
 */
extern "C" void
g_strfreev (gchar **str_array)
{
  static auto real = (void (*) (gchar **)) _hook_next ("g_strfreev");

  if (hook_mask & HOOK_STRFREEV_HOLD)
    _gate_hold (GATE_STRFREEV);
  real (str_array);
}

/**
 * @brief Fixture providing an ini file with a filter directory and custom values.
 */
class NNSConfConcurrency : public ::testing::Test
{
  protected:
  gchar *dir = NULL;
  gchar *filterdir = NULL;
  gchar *filter = NULL;
  gchar *ini = NULL;
  gchar *saved_env = NULL;
  gchar *reload_group = NULL;

  /**
   * @brief Write the ini, point NNSTREAMER_CONF at it and reload.
   */
  void SetUp () override
  {
    static guint setup_serial = 0;
    GString *content = g_string_new (NULL);
    guint i;

    reload_group = g_strdup_printf ("b4reload%u", setup_serial++);
    dir = g_dir_make_tmp ("nns-conf-XXXXXX", NULL);
    ASSERT_TRUE (dir != NULL);
    filterdir = g_build_filename (dir, "filters", NULL);
    filter = g_build_filename (filterdir,
        "libnnstreamer_filter_b4dummy" NNSTREAMER_SO_FILE_EXTENSION, NULL);
    ini = g_build_filename (dir, "nnstreamer.ini", NULL);
    ASSERT_EQ (g_mkdir (filterdir, 0755), 0);
    ASSERT_TRUE (g_file_set_contents (filter, "", 0, NULL));

    g_string_append_printf (content, "[common]\nenable_envvar=True\n");
    g_string_append_printf (content, "[filter]\nfilters=%s\n", filterdir);
    g_string_append_printf (content, "[b4]\nkey=value\n[b4stress]\n");
    for (i = 0; i < STRESS_KEYS; i++)
      g_string_append_printf (content, "k%u=v%u\n", i, i);
    g_string_append_printf (content, "[%s]\nkey=reloaded\n", reload_group);
    ASSERT_TRUE (g_file_set_contents (ini, content->str, -1, NULL));
    g_string_free (content, TRUE);

    saved_env = g_strdup (g_getenv ("NNSTREAMER_CONF"));
    g_setenv ("NNSTREAMER_CONF", ini, TRUE);
    ASSERT_TRUE (nnsconf_loadconf (TRUE));

    if (g_strcmp0 (nnsconf_get_fullpath ("b4dummy", NNSCONF_PATH_FILTERS), filter) != 0)
      GTEST_SKIP () << "The ini given by NNSTREAMER_CONF is not used.";
  }

  /**
   * @brief Restore NNSTREAMER_CONF, reload and remove the files.
   */
  void TearDown () override
  {
    hook_mask = 0;
    if (saved_env)
      g_setenv ("NNSTREAMER_CONF", saved_env, TRUE);
    else
      g_unsetenv ("NNSTREAMER_CONF");
    nnsconf_loadconf (TRUE);

    if (ini)
      g_remove (ini);
    if (filter)
      g_remove (filter);
    if (filterdir)
      g_rmdir (filterdir);
    if (dir)
      g_rmdir (dir);
    g_free (saved_env);
    g_free (reload_group);
    g_free (ini);
    g_free (filter);
    g_free (filterdir);
    g_free (dir);
  }
};

/**
 * @brief A caller arriving during a load waits for it instead of loading again.
 */
TEST_F (NNSConfConcurrency, loadWaitsForLoad)
{
  const gchar *path = NULL;

  _region_reset ();

  std::thread loader ([] {
    hook_mask = HOOK_KEYFILE;
    EXPECT_TRUE (nnsconf_loadconf (TRUE));
  });

  if (!_region_wait_entered ()) {
    loader.join ();
    GTEST_SKIP () << "g_key_file_load_from_file() is not interposed.";
  }

  std::thread reader ([&path] {
    hook_mask = HOOK_KEYFILE;
    path = nnsconf_get_fullpath ("b4dummy", NNSCONF_PATH_FILTERS);
  });

  loader.join ();
  reader.join ();

  EXPECT_EQ (region_max, 1);
  EXPECT_EQ (region_calls, 1);
  EXPECT_STREQ (path, filter);
}

/**
 * @brief A lookup does not access the cache while a new value is inserted.
 */
TEST_F (NNSConfConcurrency, customInsertExcludesLookup)
{
  static guint serial = 0;
  gchar *key = g_strdup_printf ("envkey%u", serial++);
  gchar *envname = g_strdup_printf ("NNSTREAMER_b4_%s", key);
  gchar *inserted = NULL;
  gchar *looked_up = NULL;

  gchar *primed = nnsconf_get_custom_value_string ("b4", "key");
  ASSERT_STREQ (primed, "value");
  g_free (primed);
  g_setenv (envname, "envvalue", TRUE);

  _region_reset ();
  std::thread writer ([&inserted, key] {
    hook_mask = HOOK_INSERT;
    inserted = nnsconf_get_custom_value_string ("b4", key);
  });

  if (!_region_wait_entered ()) {
    writer.join ();
    g_unsetenv (envname);
    g_free (inserted);
    g_free (envname);
    g_free (key);
    GTEST_SKIP () << "g_hash_table_insert() is not interposed.";
  }

  std::thread reader ([&looked_up] {
    hook_mask = HOOK_LOOKUP;
    looked_up = nnsconf_get_custom_value_string ("b4", "key");
  });

  writer.join ();
  reader.join ();
  g_unsetenv (envname);

  EXPECT_EQ (region_max, 1);
  EXPECT_EQ (region_calls, 2);
  EXPECT_STREQ (inserted, "envvalue");
  EXPECT_STREQ (looked_up, "value");
  g_free (inserted);
  g_free (looked_up);
  g_free (envname);
  g_free (key);
}

/**
 * @brief A cache miss that started before a forced reload waits for the reload
 *        to finish before it reads the ini file.
 */
TEST_F (NNSConfConcurrency, customMissWaitsForReload)
{
  std::atomic<bool> done{ false };
  gchar *value = NULL;
  bool done_during_reload;

  gchar *primed = nnsconf_get_custom_value_string ("b4", "key");
  ASSERT_STREQ (primed, "value");
  g_free (primed);

  _gate_reset ();
  std::thread reader ([this, &value, &done] {
    hook_mask = HOOK_LOOKUP_HOLD;
    value = nnsconf_get_custom_value_string (reload_group, "key");
    done = true;
  });

  if (!_gate_wait_arrived (GATE_LOOKUP)) {
    reader.join ();
    g_free (value);
    GTEST_SKIP () << "g_hash_table_lookup() is not interposed.";
  }

  std::thread reloader ([] {
    hook_mask = HOOK_STRFREEV_HOLD;
    EXPECT_TRUE (nnsconf_loadconf (TRUE));
  });

  if (!_gate_wait_arrived (GATE_STRFREEV)) {
    _gate_open (GATE_LOOKUP);
    reloader.join ();
    reader.join ();
    g_free (value);
    GTEST_SKIP () << "g_strfreev() is not interposed.";
  }

  _gate_open (GATE_LOOKUP);
  g_usleep (200000);
  done_during_reload = done;
  _gate_open (GATE_STRFREEV);
  reloader.join ();
  reader.join ();

  EXPECT_FALSE (done_during_reload);
  EXPECT_STREQ (value, "reloaded");
  g_free (value);
}

/**
 * @brief Loads arriving while a forced reload is resetting the configuration
 *        wait for the reload and then see the complete configuration.
 */
TEST_F (NNSConfConcurrency, loadWaitsForReloadReset)
{
  std::atomic<int> done{ 0 };
  const gchar *path = NULL;
  gboolean valid = FALSE;
  int done_during_reload;

  _gate_reset ();
  std::thread reloader ([] {
    hook_mask = HOOK_STRFREEV_HOLD;
    EXPECT_TRUE (nnsconf_loadconf (TRUE));
  });

  if (!_gate_wait_arrived (GATE_STRFREEV)) {
    reloader.join ();
    GTEST_SKIP () << "g_strfreev() is not interposed.";
  }

  std::thread finder ([&path, &done] {
    path = nnsconf_get_fullpath ("b4dummy", NNSCONF_PATH_FILTERS);
    done++;
  });
  std::thread validator ([this, &valid, &done] {
    valid = nnsconf_validate_file (NNSCONF_PATH_FILTERS, filter);
    done++;
  });

  g_usleep (200000);
  done_during_reload = done;
  _gate_open (GATE_STRFREEV);
  reloader.join ();
  finder.join ();
  validator.join ();

  EXPECT_EQ (done_during_reload, 0);
  EXPECT_STREQ (path, filter);
  EXPECT_TRUE (valid);
}

/**
 * @brief Concurrent first lookups of the same keys fill the cache consistently.
 */
TEST_F (NNSConfConcurrency, customLookupStress)
{
  std::vector<std::thread> threads;
  std::mutex fail_lock;
  guint failures = 0;
  guint t, i;

  for (t = 0; t < STRESS_THREADS; t++) {
    threads.emplace_back ([&fail_lock, &failures, t] {
      guint n;

      for (n = 0; n < STRESS_KEYS; n++) {
        guint k = (n + t * 7) % STRESS_KEYS;
        std::string key = "k" + std::to_string (k);
        std::string expected = "v" + std::to_string (k);
        gchar *v = nnsconf_get_custom_value_string ("b4stress", key.c_str ());

        if (g_strcmp0 (v, expected.c_str ()) != 0) {
          std::lock_guard<std::mutex> lk (fail_lock);
          failures++;
        }
        g_free (v);
      }
    });
  }
  for (auto &th : threads)
    th.join ();

  EXPECT_EQ (failures, 0U);

  for (i = 0; i < STRESS_KEYS; i++) {
    std::string key = "k" + std::to_string (i);
    std::string expected = "v" + std::to_string (i);
    gchar *v = nnsconf_get_custom_value_string ("b4stress", key.c_str ());

    EXPECT_STREQ (v, expected.c_str ());
    g_free (v);
  }
}

/**
 * @brief Concurrent forced reloads leave a complete configuration.
 */
TEST_F (NNSConfConcurrency, forceReloadStress)
{
  std::vector<std::thread> threads;
  guint t;

  for (t = 0; t < STRESS_THREADS; t++) {
    threads.emplace_back ([] {
      guint n;

      for (n = 0; n < 16; n++)
        EXPECT_TRUE (nnsconf_loadconf (TRUE));
    });
  }
  for (auto &th : threads)
    th.join ();

  EXPECT_STREQ (nnsconf_get_fullpath ("b4dummy", NNSCONF_PATH_FILTERS), filter);
}

/**
 * @brief Concurrent lookups of an absent key return nothing and cache nothing.
 */
TEST_F (NNSConfConcurrency, customLookupAbsent_n)
{
  std::vector<std::thread> threads;
  std::mutex fail_lock;
  guint failures = 0;
  guint t;

  for (t = 0; t < STRESS_THREADS; t++) {
    threads.emplace_back ([&fail_lock, &failures] {
      guint n;

      for (n = 0; n < 32; n++) {
        gchar *v = nnsconf_get_custom_value_string ("b4", "absent");

        if (v != NULL || nnsconf_get_custom_value_bool ("b4", "absent", TRUE) != TRUE
            || nnsconf_get_custom_value_bool ("b4", "absent", FALSE) != FALSE) {
          std::lock_guard<std::mutex> lk (fail_lock);
          failures++;
        }
        g_free (v);
      }
    });
  }
  for (auto &th : threads)
    th.join ();

  EXPECT_EQ (failures, 0U);
}

/**
 * @brief An unknown sub-plugin type yields no sub-plugins.
 */
TEST_F (NNSConfConcurrency, subpluginInfoInvalidType_n)
{
  subplugin_info_s info;

  EXPECT_EQ (nnsconf_get_subplugin_info (NNSCONF_PATH_END, &info), 0U);
  EXPECT_TRUE (info.names == NULL);
  EXPECT_TRUE (info.paths == NULL);
  EXPECT_TRUE (nnsconf_get_fullpath ("b4dummy", NNSCONF_PATH_END) == NULL);
}

/**
 * @brief Main GTest
 */
int
main (int argc, char **argv)
{
  int result = -1;

  try {
    testing::InitGoogleTest (&argc, argv);
  } catch (...) {
    g_warning ("catch 'testing::internal::<unnamed>::ClassUniqueToAlwaysTrue'");
  }

  try {
    result = RUN_ALL_TESTS ();
  } catch (...) {
    g_warning ("catch `testing::internal::GoogleTestFailureException`");
  }

  return result;
}
