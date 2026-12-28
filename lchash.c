/*
  +----------------------------------------------------------------------+
  | Copyright (c) The PHP Group                                          |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,     |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | https://www.php.net/license/3_01.txt                                 |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Author: Ilia Alshanetsky <ilia@ilia.ws>                              |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "php.h"
#include "php_ini.h"
#include "SAPI.h"
#include "ext/standard/info.h"
#include "zend_exceptions.h"
#include "zend_interfaces.h"
#include "php_lchash.h"

#if PHP_VERSION_ID >= 80000
# include "lchash_arginfo.h"
#else
# include "lchash_legacy_arginfo.h"
#endif

#include <errno.h>
#include <string.h>

/* RETURN_THROWS() is PHP 8.0+. */
#if PHP_VERSION_ID < 80000
# define RETURN_THROWS() return
#endif

/* Route klib allocations through Zend MM so they count against
 * memory_limit and show up in the debug-build leak detector. */
#define kmalloc(Z)     emalloc(Z)
#define kcalloc(N, Z)  ecalloc((N), (Z))
#define krealloc(P, Z) erealloc((P), (Z))
#define kfree(P)       efree(P)

#include "khash.h"

/* Keys and values are refcounted zend_strings. Hashing reuses the cached
 * zend_string hash and comparison is length + memcmp, so keys are
 * binary-safe. */
#define lchash_zs_hash_func(s) ((khint_t) zend_string_hash_val(s))
#define lchash_zs_eq_func(a, b) zend_string_equals((a), (b))

KHASH_INIT(lchashz, zend_string *, zend_string *, 1,
           lchash_zs_hash_func, lchash_zs_eq_func)

#define LCHASH_TABLE() ((khash_t(lchashz) *) LCHASH_G(table))

/* Without a cap, a single call with n_entries near PHP_INT_MAX would
 * run the worker into memory_limit. */
#define LCHASH_MAX_ENTRIES (1u << 20)

ZEND_DECLARE_MODULE_GLOBALS(lchash)

#define LCHASH_REQUIRE_INIT() \
	do { \
		if (LCHASH_G(table) == NULL) { \
			php_error_docref(NULL, E_WARNING, "Hash table was not initialized"); \
			RETURN_FALSE; \
		} \
	} while (0)

static void lchash_table_destroy(void)
{
	khash_t(lchashz) *h = LCHASH_TABLE();
	if (!h) {
		return;
	}
	for (khint_t k = kh_begin(h); k != kh_end(h); ++k) {
		if (kh_exist(h, k)) {
			zend_string_release(kh_key(h, k));
			zend_string_release(kh_val(h, k));
		}
	}
	kh_destroy(lchashz, h);
	LCHASH_G(table) = NULL;
}

/* ------------------------------------------------------------------------
 * OO class: LcHash
 * ------------------------------------------------------------------------ */

typedef struct _lchash_object {
	khash_t(lchashz) *table;
	uint32_t max_entries;
	zend_object std;
} lchash_object;

static zend_class_entry *lchash_ce = NULL;
static zend_object_handlers lchash_object_handlers;

#if PHP_VERSION_ID >= 80000
# define LCHASH_OBJ_PARAM    zend_object *object
# define LCHASH_OBJ_INTERN() lchash_obj_from_zend(object)
#else
# define LCHASH_OBJ_PARAM    zval *object
# define LCHASH_OBJ_INTERN() lchash_obj_from_zend(Z_OBJ_P(object))
#endif

static inline lchash_object *lchash_obj_from_zend(zend_object *obj)
{
	return (lchash_object *) ((char *) obj - offsetof(lchash_object, std));
}

static zend_object *lchash_create_object(zend_class_entry *ce)
{
	lchash_object *intern = zend_object_alloc(sizeof(lchash_object), ce);
	zend_object_std_init(&intern->std, ce);
	object_properties_init(&intern->std, ce);
	intern->std.handlers = &lchash_object_handlers;
	intern->table = NULL;
	intern->max_entries = LCHASH_MAX_ENTRIES;
	return &intern->std;
}

static void lchash_free_object(zend_object *obj)
{
	lchash_object *intern = lchash_obj_from_zend(obj);
	if (intern->table) {
		khash_t(lchashz) *h = intern->table;
		for (khint_t k = kh_begin(h); k != kh_end(h); ++k) {
			if (kh_exist(h, k)) {
				zend_string_release(kh_key(h, k));
				zend_string_release(kh_val(h, k));
			}
		}
		kh_destroy(lchashz, h);
		intern->table = NULL;
	}
	zend_object_std_dtor(&intern->std);
}

/* Allocate on first write so empty instances don't pay for
 * max_entries buckets up front. */
static inline void lchash_ensure_table(lchash_object *intern)
{
	if (UNEXPECTED(intern->table == NULL)) {
		intern->table = kh_init(lchashz);
		/* kh_resize rounds buckets; kh_put may grow at the load limit. */
		kh_resize(lchashz, intern->table, (khint_t) intern->max_entries);
	}
}

static zval *lchash_read_dimension(LCHASH_OBJ_PARAM, zval *offset, int type, zval *rv)
{
	lchash_object *intern = LCHASH_OBJ_INTERN();

	if (UNEXPECTED(offset == NULL)) {
		zend_throw_error(NULL, "Cannot read empty offset on LcHash");
		return &EG(uninitialized_zval);
	}

	/* Offset conversion may release the caller's last object reference. */
	GC_ADDREF(&intern->std);
	zend_string *tmp;
	zend_string *key = zval_get_tmp_string(offset, &tmp);
	if (UNEXPECTED(EG(exception))) {
		zend_tmp_string_release(tmp);
		OBJ_RELEASE(&intern->std);
		return &EG(uninitialized_zval);
	}

	if (UNEXPECTED(ZSTR_LEN(key) == 0)) {
		zend_throw_error(NULL, "LcHash key must not be empty");
		zend_tmp_string_release(tmp);
		OBJ_RELEASE(&intern->std);
		return &EG(uninitialized_zval);
	}

	if (intern->table != NULL) {
		khint_t iter = kh_get(lchashz, intern->table, key);
		if (iter != kh_end(intern->table)) {
			ZVAL_STR_COPY(rv, kh_val(intern->table, iter));
			zend_tmp_string_release(tmp);
			OBJ_RELEASE(&intern->std);
			return rv;
		}
	}
	ZVAL_NULL(rv);
	zend_tmp_string_release(tmp);
	OBJ_RELEASE(&intern->std);
	return rv;
}

static void lchash_write_dimension(LCHASH_OBJ_PARAM, zval *offset, zval *value)
{
	lchash_object *intern = LCHASH_OBJ_INTERN();

	if (UNEXPECTED(offset == NULL)) {
		zend_throw_error(NULL, "LcHash does not support append ($lc[] = ...)");
		return;
	}

	/* Key and value conversion may release the caller's last object reference. */
	GC_ADDREF(&intern->std);
	/* Key conversion can unset the reference containing the value zval. */
	zval value_copy;
	ZVAL_COPY(&value_copy, value);
	zend_string *key_tmp;
	zend_string *key = zval_get_tmp_string(offset, &key_tmp);
	if (UNEXPECTED(EG(exception))) {
		zend_tmp_string_release(key_tmp);
		zval_ptr_dtor(&value_copy);
		OBJ_RELEASE(&intern->std);
		return;
	}
	if (UNEXPECTED(ZSTR_LEN(key) == 0)) {
		zend_throw_error(NULL, "LcHash key must not be empty");
		zend_tmp_string_release(key_tmp);
		zval_ptr_dtor(&value_copy);
		OBJ_RELEASE(&intern->std);
		return;
	}

	/* Value conversion can call userland and replace the offset zval. */
	zend_string *stored_key = zend_string_copy(key);
	zend_string *val_tmp;
	zend_string *val_str = zval_get_tmp_string(&value_copy, &val_tmp);
	if (UNEXPECTED(EG(exception))) {
		zend_string_release(stored_key);
		zend_tmp_string_release(key_tmp);
		zend_tmp_string_release(val_tmp);
		zval_ptr_dtor(&value_copy);
		OBJ_RELEASE(&intern->std);
		return;
	}

	lchash_ensure_table(intern);

	/* kh_put sets ret to 0 for an existing key, 1 for a new bucket, and 2
	 * for a reused deleted bucket. klib keeps the key pointer only for new
	 * buckets, so the extra ref is dropped when ret == 0. */
	int ret;
	khint_t iter = kh_put(lchashz, intern->table, stored_key, &ret);
	if (UNEXPECTED(ret < 0)) {
		zend_string_release(stored_key);
		zend_tmp_string_release(key_tmp);
		zend_tmp_string_release(val_tmp);
		zend_throw_error(NULL, "kh_put failed");
		zval_ptr_dtor(&value_copy);
		OBJ_RELEASE(&intern->std);
		return;
	}

	if (ret == 0) {
		/* Copy before release: in $lc[$k] = $lc[$k], val_str can be the
		 * stored value itself. */
		zend_string_release(stored_key);
		zend_string *new_val = zend_string_copy(val_str);
		zend_string *old_val = kh_val(intern->table, iter);
		kh_val(intern->table, iter) = new_val;
		zend_string_release(old_val);
	} else {
		/* The cap is checked after kh_put. On overflow, kh_del marks the
		 * bucket deleted; any growth kh_put did stays. */
		if (UNEXPECTED(kh_size(intern->table) > intern->max_entries)) {
			kh_del(lchashz, intern->table, iter);
			zend_string_release(stored_key);
			zend_tmp_string_release(key_tmp);
			zend_tmp_string_release(val_tmp);
			zend_throw_error(NULL,
				"LcHash at capacity (%u entries)", intern->max_entries);
			zval_ptr_dtor(&value_copy);
			OBJ_RELEASE(&intern->std);
			return;
		}
		kh_val(intern->table, iter) = zend_string_copy(val_str);
	}

	zend_tmp_string_release(key_tmp);
	zend_tmp_string_release(val_tmp);
	zval_ptr_dtor(&value_copy);
	OBJ_RELEASE(&intern->std);
}

static int lchash_has_dimension(LCHASH_OBJ_PARAM, zval *offset, int check_empty)
{
	lchash_object *intern = LCHASH_OBJ_INTERN();

	if (offset == NULL || intern->table == NULL) return 0;

	/* Offset conversion may release the caller's last object reference. */
	GC_ADDREF(&intern->std);
	zend_string *tmp;
	zend_string *key = zval_get_tmp_string(offset, &tmp);
	if (UNEXPECTED(EG(exception))) {
		zend_tmp_string_release(tmp);
		OBJ_RELEASE(&intern->std);
		return 0;
	}

	int result = 0;
	if (ZSTR_LEN(key) > 0) {
		khint_t iter = kh_get(lchashz, intern->table, key);
		if (iter != kh_end(intern->table)) {
			result = 1;
			if (check_empty) {
				zend_string *v = kh_val(intern->table, iter);
				if (ZSTR_LEN(v) == 0
					|| (ZSTR_LEN(v) == 1 && ZSTR_VAL(v)[0] == '0')) {
					result = 0;
				}
			}
		}
	}
	zend_tmp_string_release(tmp);
	OBJ_RELEASE(&intern->std);
	return result;
}

static void lchash_unset_dimension(LCHASH_OBJ_PARAM, zval *offset)
{
	lchash_object *intern = LCHASH_OBJ_INTERN();

	if (offset == NULL || intern->table == NULL) return;

	/* Offset conversion may release the caller's last object reference. */
	GC_ADDREF(&intern->std);
	zend_string *tmp;
	zend_string *key = zval_get_tmp_string(offset, &tmp);
	if (UNEXPECTED(EG(exception))) {
		zend_tmp_string_release(tmp);
		OBJ_RELEASE(&intern->std);
		return;
	}

	if (ZSTR_LEN(key) > 0) {
		khint_t iter = kh_get(lchashz, intern->table, key);
		if (iter != kh_end(intern->table)) {
			zend_string_release(kh_key(intern->table, iter));
			zend_string_release(kh_val(intern->table, iter));
			kh_del(lchashz, intern->table, iter);
		}
	}
	zend_tmp_string_release(tmp);
	OBJ_RELEASE(&intern->std);
}

PHP_METHOD(LcHash, __construct)
{
	zend_long n_entries = LCHASH_MAX_ENTRIES;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(n_entries)
	ZEND_PARSE_PARAMETERS_END();

	if (n_entries <= 0) {
		zend_throw_error(NULL, "LcHash n_entries must be positive");
		RETURN_THROWS();
	}
	if (n_entries > (zend_long) LCHASH_MAX_ENTRIES) {
		zend_throw_error(NULL,
			"LcHash n_entries " ZEND_LONG_FMT " exceeds the cap of %u",
			n_entries, (unsigned) LCHASH_MAX_ENTRIES);
		RETURN_THROWS();
	}

	lchash_object *intern = lchash_obj_from_zend(Z_OBJ_P(ZEND_THIS));
	if (UNEXPECTED(intern->table != NULL)) {
		zend_throw_error(NULL, "LcHash is already constructed");
		RETURN_THROWS();
	}
	intern->max_entries = (uint32_t) n_entries;
}

/* ------------------------------------------------------------------------
 * Module lifecycle
 * ------------------------------------------------------------------------ */

static int (*lchash_orig_sapi_activate)(void) = NULL;
static int (*lchash_orig_sapi_deactivate)(void) = NULL;

/* FrankenPHP worker mode runs module RSHUTDOWN only when the worker script
 * exits, but calls sapi_deactivate() after every HTTP request and
 * sapi_activate() before the next one. PHP code still runs in between:
 * destructors of the handler's return value and arguments, and the worker
 * loop body. Freeing the table at both points keeps it scoped to one HTTP
 * request. In other SAPIs these run outside RINIT..RSHUTDOWN, when there is
 * no table. */
static int lchash_sapi_activate(void)
{
#if defined(COMPILE_DL_LCHASH) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	lchash_table_destroy();
	return lchash_orig_sapi_activate ? lchash_orig_sapi_activate() : SUCCESS;
}

static int lchash_sapi_deactivate(void)
{
#if defined(COMPILE_DL_LCHASH) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	lchash_table_destroy();
	return lchash_orig_sapi_deactivate ? lchash_orig_sapi_deactivate() : SUCCESS;
}

static PHP_GINIT_FUNCTION(lchash)
{
#if defined(COMPILE_DL_LCHASH) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	memset(lchash_globals, 0, sizeof(*lchash_globals));
}

PHP_MINIT_FUNCTION(lchash)
{
	lchash_ce = register_class_LcHash();
	lchash_ce->create_object = lchash_create_object;
#if PHP_VERSION_ID >= 80100
	lchash_ce->ce_flags |= ZEND_ACC_NOT_SERIALIZABLE;
#else
	lchash_ce->serialize = zend_class_serialize_deny;
	lchash_ce->unserialize = zend_class_unserialize_deny;
#endif

	memcpy(&lchash_object_handlers, zend_get_std_object_handlers(),
		sizeof(zend_object_handlers));
	lchash_object_handlers.offset = offsetof(lchash_object, std);
	lchash_object_handlers.free_obj = lchash_free_object;
	lchash_object_handlers.clone_obj = NULL;
	lchash_object_handlers.read_dimension = lchash_read_dimension;
	lchash_object_handlers.write_dimension = lchash_write_dimension;
	lchash_object_handlers.has_dimension = lchash_has_dimension;
	lchash_object_handlers.unset_dimension = lchash_unset_dimension;

	/* A module loaded with dl() is unloaded at request end, which would
	 * leave a later wrapper chained to unmapped code. */
	if (type == MODULE_PERSISTENT) {
		lchash_orig_sapi_activate = sapi_module.activate;
		sapi_module.activate = lchash_sapi_activate;
		lchash_orig_sapi_deactivate = sapi_module.deactivate;
		sapi_module.deactivate = lchash_sapi_deactivate;
	}

	return SUCCESS;
}

PHP_MSHUTDOWN_FUNCTION(lchash)
{
	if (sapi_module.activate == lchash_sapi_activate) {
		sapi_module.activate = lchash_orig_sapi_activate;
	}
	if (sapi_module.deactivate == lchash_sapi_deactivate) {
		sapi_module.deactivate = lchash_orig_sapi_deactivate;
	}
	return SUCCESS;
}

PHP_RINIT_FUNCTION(lchash)
{
#if defined(COMPILE_DL_LCHASH) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	/* Free a table left over from a request whose RSHUTDOWN didn't run. */
	if (LCHASH_G(table)) {
		lchash_table_destroy();
	}
	return SUCCESS;
}

PHP_RSHUTDOWN_FUNCTION(lchash)
{
	lchash_table_destroy();
	return SUCCESS;
}

PHP_MINFO_FUNCTION(lchash)
{
	php_info_print_table_start();
	php_info_print_table_row(2, "lchash support", "enabled");
	php_info_print_table_row(2, "Version", PHP_LCHASH_VERSION);
	php_info_print_table_row(2, "Backend", "klib khash");
	php_info_print_table_end();
}

/* ------------------------------------------------------------------------
 * Procedural userland functions
 * ------------------------------------------------------------------------ */

PHP_FUNCTION(lchash_create)
{
	zend_long n_entries;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(n_entries)
	ZEND_PARSE_PARAMETERS_END();

	if (n_entries <= 0) {
		php_error_docref(NULL, E_WARNING, "Number of entries must be positive");
		RETURN_FALSE;
	}
	if (n_entries > (zend_long) LCHASH_MAX_ENTRIES) {
		php_error_docref(NULL, E_WARNING,
			"Number of entries " ZEND_LONG_FMT " exceeds the cap of %u",
			n_entries, (unsigned) LCHASH_MAX_ENTRIES);
		RETURN_FALSE;
	}
	if (LCHASH_G(table)) {
		php_error_docref(NULL, E_WARNING, "Hash table already exists");
		RETURN_FALSE;
	}

	khash_t(lchashz) *h = kh_init(lchashz);
	/* khash rounds its bucket load limit with +0.5. Reserve enough
	 * buckets to avoid rehashes during the first n_entries inserts. */
	kh_resize(lchashz, h, (khint_t) ((n_entries - 0.5) / __ac_HASH_UPPER) + 1);
	LCHASH_G(table) = h;
	RETURN_TRUE;
}

PHP_FUNCTION(lchash_destroy)
{
	ZEND_PARSE_PARAMETERS_NONE();

	LCHASH_REQUIRE_INIT();

	lchash_table_destroy();
	RETURN_TRUE;
}

PHP_FUNCTION(lchash_insert)
{
	zend_string *key, *val;

	ZEND_PARSE_PARAMETERS_START(2, 2)
		Z_PARAM_STR(key)
		Z_PARAM_STR(val)
	ZEND_PARSE_PARAMETERS_END();

	LCHASH_REQUIRE_INIT();

	if (ZSTR_LEN(key) == 0) {
		php_error_docref(NULL, E_WARNING, "Key must not be empty");
		RETURN_FALSE;
	}

	khash_t(lchashz) *h = LCHASH_TABLE();

	/* ret == 0 means the key exists: first writer wins, as with glibc
	 * hsearch(ENTER). The cap is checked after kh_put; on overflow,
	 * kh_del undoes the insert. */
	zend_string *stored_key = zend_string_copy(key);
	int ret;
	khint_t iter = kh_put(lchashz, h, stored_key, &ret);
	if (UNEXPECTED(ret < 0)) {
		zend_string_release(stored_key);
		php_error_docref(NULL, E_WARNING, "kh_put failed");
		RETURN_FALSE;
	}
	if (ret == 0) {
		zend_string_release(stored_key);
		RETURN_TRUE;
	}
	if (UNEXPECTED(kh_size(h) > LCHASH_MAX_ENTRIES)) {
		kh_del(lchashz, h, iter);
		zend_string_release(stored_key);
		php_error_docref(NULL, E_WARNING,
			"Hash table at capacity (%u entries)", LCHASH_MAX_ENTRIES);
		RETURN_FALSE;
	}
	kh_val(h, iter) = zend_string_copy(val);
	RETURN_TRUE;
}

PHP_FUNCTION(lchash_find)
{
	zend_string *key;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_STR(key)
	ZEND_PARSE_PARAMETERS_END();

	LCHASH_REQUIRE_INIT();

	if (ZSTR_LEN(key) == 0) {
		RETURN_FALSE;
	}

	khash_t(lchashz) *h = LCHASH_TABLE();
	khint_t iter = kh_get(lchashz, h, key);
	if (iter == kh_end(h)) {
		RETURN_FALSE;
	}
	RETURN_STR_COPY(kh_val(h, iter));
}

/* ------------------------------------------------------------------------
 * Module entry
 * ------------------------------------------------------------------------ */

zend_module_entry lchash_module_entry = {
	STANDARD_MODULE_HEADER,
	"lchash",
	ext_functions,           /* generated by gen_stub.php into lchash_arginfo.h */
	PHP_MINIT(lchash),
	PHP_MSHUTDOWN(lchash),
	PHP_RINIT(lchash),
	PHP_RSHUTDOWN(lchash),
	PHP_MINFO(lchash),
	PHP_LCHASH_VERSION,
	PHP_MODULE_GLOBALS(lchash),
	PHP_GINIT(lchash),
	NULL,                    /* GSHUTDOWN */
	NULL,                    /* post-deactivate */
	STANDARD_MODULE_PROPERTIES_EX
};

#ifdef COMPILE_DL_LCHASH
# ifdef ZTS
ZEND_TSRMLS_CACHE_DEFINE()
# endif
ZEND_GET_MODULE(lchash)
#endif
