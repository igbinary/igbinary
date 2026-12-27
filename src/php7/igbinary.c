/*
  +----------------------------------------------------------------------+
  | See COPYING file for further copyright information                   |
  +----------------------------------------------------------------------+
  | Author: Oleg Grenrus <oleg.grenrus@dynamoid.com>                     |
  | See CREDITS for contributors                                         |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef PHP_WIN32
# include "ig_win32.h"
#endif

#include "php.h"
#include "php_ini.h"
#include "Zend/zend_alloc.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_interfaces.h"
#include "Zend/zend_objects.h"
#include "Zend/zend_compile.h" /* ZEND_ACC_NOT_SERIALIZABLE */
#include "ext/standard/info.h"
#include "ext/standard/php_var.h"
#include <inttypes.h> /* PRId32/PRId64 used by ZEND_LONG_FMT */

#if PHP_VERSION_ID >= 80100
#include "Zend/zend_enum.h"
#endif

#if HAVE_PHP_SESSION
# include "ext/session/php_session.h"
#endif

#include "ext/standard/php_incomplete_class.h"

#if PHP_VERSION_ID < 70400
#define zend_get_properties_for(struc, purpose) Z_OBJPROP_P((struc))

#define zend_release_properties(ht) do {} while (0)
#endif

#if PHP_VERSION_ID < 70300
#define zend_string_efree(s) zend_string_release((s))
#define GC_ADDREF(p) (++GC_REFCOUNT((p)))
#define GC_DELREF(p) (--GC_REFCOUNT((p)))
#endif

#if defined(HAVE_APCU_SUPPORT)
# include "ext/apcu/apc_serializer.h"
#endif /* HAVE_APCU_SUPPORT */

#include "php_igbinary.h"

#include "igbinary.h"
#include "igbinary_macros.h"

#include <assert.h>
#include <ctype.h>

#ifndef PHP_WIN32
# include <inttypes.h>
# include <stdbool.h>
# include <stdint.h>
#endif

#include <stddef.h>
#include "hash.h"
#include "hash_ptr.h"
#include "zend_alloc.h"
#include "igbinary_zend_hash.h"

#if HAVE_PHP_SESSION
/** Session serializer function prototypes. */
PS_SERIALIZER_FUNCS(igbinary);
#if defined(COMPILE_DL_SESSION)
static bool registered_igbinary_session_serializer = false;
#endif
#endif /* HAVE_PHP_SESSION */

#if defined(HAVE_APCU_SUPPORT)
/** Apc serializer function prototypes */
static int APC_SERIALIZER_NAME(igbinary) (APC_SERIALIZER_ARGS);
static int APC_UNSERIALIZER_NAME(igbinary) (APC_UNSERIALIZER_ARGS);
#endif

static zend_always_inline HashTable *HASH_OF_OBJECT(zval *p) {
	ZEND_ASSERT(Z_TYPE_P(p) == IS_OBJECT);
	return Z_OBJ_HT_P(p)->get_properties(
#if PHP_VERSION_ID >= 80000
			Z_OBJ_P(p)
#else
			p
#endif
	);
}

#if PHP_VERSION_ID < 70300
#define zend_string_release_ex(s, persistent) zend_string_release((s))

static zend_always_inline void zval_ptr_dtor_str(zval *zval_ptr)
{
	if (Z_REFCOUNTED_P(zval_ptr) && !Z_DELREF_P(zval_ptr)) {
		ZEND_ASSERT(Z_TYPE_P(zval_ptr) == IS_STRING);
		ZEND_ASSERT(!ZSTR_IS_INTERNED(Z_STR_P(zval_ptr)));
		ZEND_ASSERT(!(GC_FLAGS(Z_STR_P(zval_ptr)) & IS_STR_PERSISTENT));
		efree(Z_STR_P(zval_ptr));
	}
}
#endif

#define RETURN_1_IF_NON_ZERO(cmd) \
  if (UNEXPECTED((cmd) != 0)) {   \
    return 1;                     \
  }

#define FAIL_IF_NON_ZERO(cmd) \
  if (UNEXPECTED((cmd) != 0)) {   \
    goto fail;                    \
  }

#if PHP_VERSION_ID >= 80000
# define IGBINARY_HAS_UNSERIALIZE(ce) ((ce)->__unserialize != NULL)
#elif PHP_VERSION_ID >= 70400
# define IGBINARY_HAS_UNSERIALIZE(ce) zend_hash_str_exists(&(ce)->function_table, "__unserialize", sizeof("__unserialize") - 1)
#else
# define IGBINARY_HAS_UNSERIALIZE(ce) (0)
#endif

#if PHP_VERSION_ID >= 80000
# define igbinary_is_valid_class_name(name) zend_is_valid_class_name(name)
#else
/* Copy of zend_is_valid_class_name(), which is exported since php 8.0 */
static bool igbinary_is_valid_class_name(zend_string *name) {
	static const uint32_t valid_chars[8] = {
		0x00000000,
		0x03ff0000,
		0x97fffffe,
		0x07fffffe,
		0xffffffff,
		0xffffffff,
		0xffffffff,
		0xffffffff,
	};
	size_t i;
	for (i = 0; i < ZSTR_LEN(name); i++) {
		unsigned char c = ZSTR_VAL(name)[i];
		if (!(valid_chars[c >> 5] & (1u << (c & 0x1f)))) {
			return false;
		}
	}
	return true;
}
#endif

#if PHP_VERSION_ID >= 80300
# define igbinary_zval_value_name(zv) zend_zval_value_name(zv)
#else
# define igbinary_zval_value_name(zv) zend_zval_type_name(zv)
#endif

#if PHP_VERSION_ID >= 80000
# define igbinary_value_error zend_value_error
#else
# define igbinary_value_error(...) zend_throw_error(NULL, __VA_ARGS__)
#endif

#ifdef ZEND_ACC_NOT_SERIALIZABLE
# define IGBINARY_IS_NOT_SERIALIZABLE(ce) UNEXPECTED((ce)->ce_flags & (ZEND_ACC_NOT_SERIALIZABLE | ZEND_ACC_ANON_CLASS))
# define IGBINARY_IS_NOT_UNSERIALIZABLE(ce) IGBINARY_IS_NOT_SERIALIZABLE(ce)
#elif PHP_VERSION_ID >= 70400
# define IGBINARY_IS_NOT_SERIALIZABLE(ce) UNEXPECTED((ce)->serialize == zend_class_serialize_deny)
# define IGBINARY_IS_NOT_UNSERIALIZABLE(ce) UNEXPECTED((ce)->unserialize == zend_class_unserialize_deny)
#else
// Because '__serialize' is not available prior to 7.4, this check is redundant.
# define IGBINARY_IS_NOT_SERIALIZABLE(ce) (0)
# define IGBINARY_IS_NOT_UNSERIALIZABLE(ce) (0)
#endif


/* {{{ Types */
enum igbinary_type {
	/* 00 */ igbinary_type_null,			/**< Null. */

	/* 01 */ igbinary_type_ref8,			/**< Array reference. */
	/* 02 */ igbinary_type_ref16,			/**< Array reference. */
	/* 03 */ igbinary_type_ref32,			/**< Array reference. */

	/* 04 */ igbinary_type_bool_false,		/**< Boolean true. */
	/* 05 */ igbinary_type_bool_true,		/**< Boolean false. */

	/* 06 */ igbinary_type_long8p,			/**< Long 8bit positive. */
	/* 07 */ igbinary_type_long8n,			/**< Long 8bit negative. */
	/* 08 */ igbinary_type_long16p,			/**< Long 16bit positive. */
	/* 09 */ igbinary_type_long16n,			/**< Long 16bit negative. */
	/* 0a */ igbinary_type_long32p,			/**< Long 32bit positive. */
	/* 0b */ igbinary_type_long32n,			/**< Long 32bit negative. */

	/* 0c */ igbinary_type_double,			/**< Double. */

	/* 0d */ igbinary_type_string_empty,	/**< Empty string. */

	/* 0e */ igbinary_type_string_id8,		/**< String id. */
	/* 0f */ igbinary_type_string_id16,		/**< String id. */
	/* 10 */ igbinary_type_string_id32,		/**< String id. */

	/* 11 */ igbinary_type_string8,			/**< String. */
	/* 12 */ igbinary_type_string16,		/**< String. */
	/* 13 */ igbinary_type_string32,		/**< String. */

	/* 14 */ igbinary_type_array8,			/**< Array. */
	/* 15 */ igbinary_type_array16,			/**< Array. */
	/* 16 */ igbinary_type_array32,			/**< Array. */

	/* 17 */ igbinary_type_object8,			/**< Object. */
	/* 18 */ igbinary_type_object16,		/**< Object. */
	/* 19 */ igbinary_type_object32,		/**< Object. */

	/* 1a */ igbinary_type_object_id8,		/**< Object class name string id. */
	/* 1b */ igbinary_type_object_id16,		/**< Object class name string id. */
	/* 1c */ igbinary_type_object_id32,		/**< Object class name string id. */

	/* 1d */ igbinary_type_object_ser8,		/**< Object serialized data. */
	/* 1e */ igbinary_type_object_ser16,	/**< Object serialized data. */
	/* 1f */ igbinary_type_object_ser32,	/**< Object serialized data. */

	/* 20 */ igbinary_type_long64p,			/**< Long 64bit positive. */
	/* 21 */ igbinary_type_long64n,			/**< Long 64bit negative. */

	/* 22 */ igbinary_type_objref8,			/**< Object reference. */
	/* 23 */ igbinary_type_objref16,		/**< Object reference. */
	/* 24 */ igbinary_type_objref32,		/**< Object reference. */

	/* 25 */ igbinary_type_ref,				/**< Simple reference */
	/* 26 */ igbinary_type_string64,		/**< String larger than 4GB (originally, php strings had a limit of 32-bit lengths). */
	/* 27 */ igbinary_type_enum_case,		/**< PHP 8.1 Enum case. */
};

/* Defers calls to zval_ptr_dtor for values that are refcounted. */
struct deferred_dtor_tracker {
	zval *zvals;           /**< refcounted objects and arrays to call dtor on after unserializing. See i_zval_ptr_dtor */
	size_t count;    /**< count of refcounted in array for calls to dtor */
	size_t capacity; /**< capacity of refcounted in array for calls to dtor */
};

/** Serializer data.
 * @author Oleg Grenrus <oleg.grenrus@dynamoid.com>
 */
struct igbinary_serialize_data {
	uint8_t *buffer;               /**< Buffer. */
	size_t buffer_size;            /**< Buffer size. */
	size_t buffer_capacity;        /**< Buffer capacity. */
	bool scalar;                   /**< Serializing scalar. */
	bool compact_strings;          /**< Check for duplicate strings. */
	struct hash_si strings;        /**< Hash of already serialized strings. */
	struct hash_si_ptr references; /**< Hash of already serialized potential references. (non-NULL uintptr_t => int32_t) */
	uint32_t references_id;        /**< Number of things that the unserializer might think are references. >= length of references */
	uint32_t string_count;         /**< Serialized string count, used for back referencing */
	bool has_objects_as_null;      /**< Whether references contains objects that were serialized as null. */

	struct deferred_dtor_tracker deferred_dtor_tracker;  /**< refcounted objects and arrays to call dtor on after serializing. See i_zval_ptr_dtor */
};

/*
Object {
   reference {scalar, object, array, null} (convert to reference, share reference in zval_ref)
   object {} (convert to zend_object, share zend_object* in reference)
   array {} (convert to zend_array, share zend_array* in reference)
   empty array {} (use ZVAL_EMPTY_ARRAY to create zvals)
}
*/
enum zval_ref_type {
	IG_REF_IS_REFERENCE,   // Points to zend_reference
	IG_REF_IS_OBJECT,      // Points to zend_object
	IG_REF_IS_ARRAY,       // Points to zend_array
#if PHP_VERSION_ID >= 70300
	IG_REF_IS_EMPTY_ARRAY, // Use the macro ZVAL_EMPTY_ARRAY to create a pointer to the empty array with the correct type info flags.
#endif
};

struct igbinary_value_ref {
	// We reuse temporary values for object properties that are references or arrays.
	union {
		zend_reference *reference;
		zend_object *object;
		zend_array *array;
	} reference;
	enum zval_ref_type type;
};

struct deferred_unserialize_call {
	zval param;          /* The array parameter passed to the __unserialize call */
	zend_object *object; /* The object which has a deferred call to __unserialize that is going to get called. */
};

struct deferred_call {
	union {
		zend_object *wakeup;
#if PHP_VERSION_ID >= 70400
		/* Currently, zvals are safe to relocate */
		struct deferred_unserialize_call unserialize;
#endif
	} data;
#if PHP_VERSION_ID >= 70400
	zend_bool is_unserialize;
#endif
};
/** Unserializer data.
 * @author Oleg Grenrus <oleg.grenrus@dynamoid.com>
 */
struct igbinary_unserialize_data {
	const uint8_t *buffer;          /**< Buffer with bytes to unserialize. */
	const uint8_t *buffer_end;      /**< Buffer size. */
	const uint8_t *buffer_ptr;      /**< Current read offset. */

	zend_string **strings;          /**< Unserialized strings. */
	size_t strings_count;           /**< Unserialized string count. */
	size_t strings_capacity;        /**< Unserialized string array capacity. */

	struct igbinary_value_ref *references; /**< Unserialized Arrays/Objects/References */
	size_t references_count;        /**< Unserialized array/objects count. */
	size_t references_capacity;     /**< Unserialized array/object array capacity. */

	struct deferred_call *deferred; /**< objects&data for calls to __unserialize/__wakeup */
	size_t deferred_capacity;     /**< capacity of objects in array for calls to __unserialize/__wakeup */
	uint32_t deferred_count;        /**< count of objects in array for calls to __unserialize/__wakeup. NOTE: Current php releases including 8.1 limit the total number of objects to a 32-bit integer. */
	zend_bool deferred_finished;    /**< whether the deferred calls were performed */
	struct deferred_dtor_tracker deferred_dtor_tracker;  /**< refcounted objects and arrays to call dtor on after unserializing. See i_zval_ptr_dtor */
#if PHP_VERSION_ID >= 70400
	HashTable *ref_props; /**< objects&data for calls to __unserialize/__wakeup */
#endif
	zend_long cur_depth;            /**< current depth of nested arrays and objects */
	zend_long max_depth;            /**< snapshot of unserialize_max_depth ini at entry, or the max_depth option */
	HashTable *allowed_classes;     /**< lowercase names of the classes that can be instantiated, or NULL for all classes */
};

#define IGB_REF_VAL_2(igsd, n)	((igsd)->references[(n)])
#define IGB_NEEDS_MORE_DATA(igsd, n)	UNEXPECTED((size_t)((igsd)->buffer_end - (igsd)->buffer_ptr) < (n))
#define IGB_REMAINING_BYTES(igsd)	((unsigned int)((igsd)->buffer_end - (igsd)->buffer_ptr))
#define IGB_BUFFER_OFFSET(igsd)	((unsigned int)((igsd)->buffer_ptr - (igsd)->buffer))

#define WANT_CLEAR (0)
#define WANT_REF   (1 << 1)

/* Value of igsd->references for objects that were serialized as null, e.g. when Serializable::serialize() returned null. */
#define IGBINARY_REFERENCE_TO_NULL ((uint32_t)0xfffffffe)
/* Returned by igbinary_serialize_object() when it serialized the object as null. */
#define IGBINARY_SERIALIZED_AS_NULL 2

#if PHP_VERSION_ID >= 80000
# define IGBINARY_SLEEP_E_LEVEL E_WARNING
#else
# define IGBINARY_SLEEP_E_LEVEL E_NOTICE
#endif

/* }}} */
/* {{{ Serializing functions prototypes */
zend_always_inline static int igbinary_serialize_data_init(struct igbinary_serialize_data *igsd, bool scalar);
zend_always_inline static void igbinary_serialize_data_deinit(struct igbinary_serialize_data *igsd);

zend_always_inline static void igbinary_serialize_header(struct igbinary_serialize_data *igsd);

zend_always_inline static int igbinary_serialize8(struct igbinary_serialize_data *igsd, uint8_t i);
zend_always_inline static int igbinary_serialize16(struct igbinary_serialize_data *igsd, uint16_t i);
zend_always_inline static int igbinary_serialize32(struct igbinary_serialize_data *igsd, uint32_t i);
zend_always_inline static int igbinary_serialize64(struct igbinary_serialize_data *igsd, uint64_t i);

zend_always_inline static int igbinary_serialize_null(struct igbinary_serialize_data *igsd);
zend_always_inline static int igbinary_serialize_bool(struct igbinary_serialize_data *igsd, int b);
zend_always_inline static int igbinary_serialize_long(struct igbinary_serialize_data *igsd, zend_long l);
zend_always_inline static int igbinary_serialize_double(struct igbinary_serialize_data *igsd, double d);
zend_always_inline static int igbinary_serialize_string(struct igbinary_serialize_data *igsd, zend_string *s);
zend_always_inline static int igbinary_serialize_chararray(struct igbinary_serialize_data *igsd, const char *s, size_t len);

zend_always_inline static int igbinary_serialize_array(struct igbinary_serialize_data *igsd, zval *z, bool object, bool incomplete_class, bool serialize_props);
zend_always_inline static int igbinary_serialize_array_ref(struct igbinary_serialize_data *igsd, zval *z, bool object);
zend_always_inline static int igbinary_serialize_object_name(struct igbinary_serialize_data *igsd, zend_string *name);
zend_always_inline static int igbinary_serialize_object(struct igbinary_serialize_data *igsd, zval *z);

static int igbinary_serialize_zval(struct igbinary_serialize_data *igsd, zval *z);
/* }}} */
/* {{{ Unserializing functions prototypes */
zend_always_inline static int igbinary_unserialize_data_init(struct igbinary_unserialize_data *igsd);
static int igbinary_unserialize_with_options(const uint8_t *buf, size_t buf_len, zval *z, HashTable *allowed_classes, zend_long max_depth);
zend_always_inline static void igbinary_unserialize_data_deinit(struct igbinary_unserialize_data *igsd);

zend_always_inline static int igbinary_unserialize_header(struct igbinary_unserialize_data *igsd);

zend_always_inline static uint8_t igbinary_unserialize8(struct igbinary_unserialize_data *igsd);
zend_always_inline static uint16_t igbinary_unserialize16(struct igbinary_unserialize_data *igsd);
zend_always_inline static uint32_t igbinary_unserialize32(struct igbinary_unserialize_data *igsd);
zend_always_inline static uint64_t igbinary_unserialize64(struct igbinary_unserialize_data *igsd);

zend_always_inline static int igbinary_unserialize_long(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zend_long *ret);
zend_always_inline static int igbinary_unserialize_double(struct igbinary_unserialize_data *igsd, double *ret);
zend_always_inline static zend_string *igbinary_unserialize_string(struct igbinary_unserialize_data *igsd, enum igbinary_type t);
zend_always_inline static zend_string *igbinary_unserialize_chararray(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zend_bool check_interned);

zend_always_inline static int igbinary_unserialize_array(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, int flags, zend_bool create_ref);
zend_always_inline static int igbinary_unserialize_object(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, int flags);
static int igbinary_unserialize_object_ser(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, zend_class_entry *ce);

static int igbinary_unserialize_zval(struct igbinary_unserialize_data *igsd, zval *const z, int flags);
/* }}} */
/* {{{ arginfo */
ZEND_BEGIN_ARG_INFO_EX(arginfo_igbinary_serialize, 0, 0, 1)
	ZEND_ARG_INFO(0, value)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_igbinary_unserialize, 0, 0, 1)
	ZEND_ARG_INFO(0, str)
#if PHP_VERSION_ID >= 80000
	ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
#else
	ZEND_ARG_ARRAY_INFO(0, options, 0)
#endif
ZEND_END_ARG_INFO()
/* }}} */
/* {{{ igbinary_functions[] */
/** Exported php functions. */
zend_function_entry igbinary_functions[] = {
	PHP_FE(igbinary_serialize,                arginfo_igbinary_serialize)
	PHP_FE(igbinary_unserialize,              arginfo_igbinary_unserialize)
	PHP_FE_END
};
/* }}} */

/* {{{ igbinary dependencies */
static const zend_module_dep igbinary_module_deps[] = {
	ZEND_MOD_REQUIRED("standard")
#if HAVE_PHP_SESSION && !defined(COMPILE_DL_SESSION)
	ZEND_MOD_REQUIRED("session")
#endif
#if defined(HAVE_APCU_SUPPORT)
	ZEND_MOD_OPTIONAL("apcu")
#endif
	ZEND_MOD_END
};
/* }}} */

/* {{{ igbinary_module_entry */
zend_module_entry igbinary_module_entry = {
	STANDARD_MODULE_HEADER_EX, NULL,
	igbinary_module_deps,
	"igbinary",
	igbinary_functions,
	PHP_MINIT(igbinary),
	PHP_MSHUTDOWN(igbinary),
	NULL,
	NULL,
	PHP_MINFO(igbinary),
	PHP_IGBINARY_VERSION,
	STANDARD_MODULE_PROPERTIES
};
/* }}} */

ZEND_DECLARE_MODULE_GLOBALS(igbinary)

/* {{{ ZEND_GET_MODULE */
#ifdef COMPILE_DL_IGBINARY
ZEND_GET_MODULE(igbinary)
#endif
/* }}} */

/* {{{ INI entries */
PHP_INI_BEGIN()
	STD_PHP_INI_BOOLEAN("igbinary.compact_strings",       "1",    PHP_INI_ALL, OnUpdateBool, compact_strings,       zend_igbinary_globals, igbinary_globals)
	STD_PHP_INI_ENTRY  ("igbinary.unserialize_max_depth", "4096", PHP_INI_ALL, OnUpdateLong, unserialize_max_depth, zend_igbinary_globals, igbinary_globals)
PHP_INI_END()
/* }}} */

/* {{{ php_igbinary_init_globals */
static void php_igbinary_init_globals(zend_igbinary_globals *igbinary_globals) {
	igbinary_globals->compact_strings = 1;
	igbinary_globals->unserialize_max_depth = 4096;
}
/* }}} */

/* {{{ PHP_MINIT_FUNCTION */
/**
 * The module init function.
 * This allocates the persistent resources of this PHP module.
 */
PHP_MINIT_FUNCTION(igbinary) {
	(void)type;
	(void)module_number;
	ZEND_INIT_MODULE_GLOBALS(igbinary, php_igbinary_init_globals, NULL);

#if HAVE_PHP_SESSION
#if !defined(COMPILE_DL_SESSION)
	php_session_register_serializer("igbinary",
		PS_SERIALIZER_ENCODE_NAME(igbinary),
		PS_SERIALIZER_DECODE_NAME(igbinary));
#elif PHP_VERSION_ID >= 80200
	/* Because igbinary's session support depends on function pointers from the session module,
	 * igbinary can only install session serializers/unserializers if the session module was initialized before igbinary was (MINIT). */
	zend_module_entry *session_module = zend_hash_str_find_ptr(&module_registry, "session", sizeof("session") - 1);
	if (session_module && session_module->module_started && session_module->globals_size) {
		php_ps_globals *session_globals;
#ifdef ZTS
		/* Note that TSRMG_STATIC can't be used because `ps_globals_id` is a C symbol defined in session.so,
		 * and if that symbol was undefined then igbinary.so couldn't be used. */
		session_globals = ((php_ps_globals*) (*((void ***) tsrm_get_ls_cache()))[TSRM_UNSHUFFLE_RSRC_ID(*session_module->globals_id_ptr)]);
#else
		session_globals = session_module->globals_ptr;
#endif
		php_session_register_serializer_func_t register_serializer = session_globals ? session_globals->register_serializer : NULL;
		if (register_serializer) {
			register_serializer("igbinary",
				PS_SERIALIZER_ENCODE_NAME(igbinary),
				PS_SERIALIZER_DECODE_NAME(igbinary));
			registered_igbinary_session_serializer = true;
		}
	}
#endif
#endif

#if defined(HAVE_APCU_SUPPORT)
	apc_register_serializer("igbinary",
		APC_SERIALIZER_NAME(igbinary),
		APC_UNSERIALIZER_NAME(igbinary),
		NULL);
#endif

	REGISTER_INI_ENTRIES();

	return SUCCESS;
}
/* }}} */
/* {{{ PHP_MSHUTDOWN_FUNCTION */
/**
 * The module shutdown function.
 * This cleans up all persistent resources of this PHP module.
 */
PHP_MSHUTDOWN_FUNCTION(igbinary) {
	(void)type;
	(void)module_number;

#ifdef ZTS
	ts_free_id(igbinary_globals_id);
#endif

	/*
	 * Clean up ini entries.
	 * Aside: It seems like the php_session_register_serializer unserializes itself, since MSHUTDOWN in ext/wddx/wddx.c doesn't exist?
	 */
	UNREGISTER_INI_ENTRIES();

	return SUCCESS;
}
/* }}} */
/* {{{ PHP_MINFO_FUNCTION */
PHP_MINFO_FUNCTION(igbinary) {
	(void)zend_module;
	php_info_print_table_start();
	php_info_print_table_row(2, "igbinary support", "enabled");
	php_info_print_table_row(2, "igbinary version", PHP_IGBINARY_VERSION);
#if defined(HAVE_APCU_SUPPORT)
	php_info_print_table_row(2, "igbinary APCu serializer ABI", APC_SERIALIZER_ABI);
#else
	php_info_print_table_row(2, "igbinary APCu serializer ABI", "no");
#endif
#if HAVE_PHP_SESSION
#if !defined(COMPILE_DL_SESSION)
	php_info_print_table_row(2, "igbinary session support", "yes");
#else
	php_info_print_table_row(2, "igbinary session support", registered_igbinary_session_serializer ? "yes" : "no");
#endif
#else
	php_info_print_table_row(2, "igbinary session support", "no");
#endif
	php_info_print_table_end();

	DISPLAY_INI_ENTRIES();
}
/* }}} */

/* {{{ igsd management */
/* Append to list of references to take out later. Returns SIZE_MAX on allocation error. */
static zend_always_inline size_t igsd_append_ref(struct igbinary_unserialize_data *igsd, struct igbinary_value_ref v)
{
	size_t ref_n;
	if (igsd->references_count + 1 >= igsd->references_capacity) {
		igsd->references_capacity *= 2;

		struct igbinary_value_ref *new_references = erealloc(igsd->references, sizeof(igsd->references[0]) * igsd->references_capacity);
		if (UNEXPECTED(new_references == NULL)) {
			return SIZE_MAX;
		}
		igsd->references = new_references;
	}

	ref_n = igsd->references_count++;
	IGB_REF_VAL_2(igsd, ref_n) = v;
	return ref_n;
}

static zend_always_inline int igsd_ensure_defer_capacity(struct igbinary_unserialize_data *igsd) {
	if (igsd->deferred_count >= igsd->deferred_capacity) {
		if (igsd->deferred_capacity == 0) {
			igsd->deferred_capacity = 2;
			igsd->deferred = emalloc(sizeof(igsd->deferred[0]) * igsd->deferred_capacity);
		} else {
			igsd->deferred_capacity *= 2;
			struct deferred_call *old_deferred = igsd->deferred;
			igsd->deferred = erealloc(old_deferred, sizeof(igsd->deferred[0]) * igsd->deferred_capacity);
			if (UNEXPECTED(igsd->deferred == NULL)) {
				igsd->deferred = old_deferred;
				return 1;
			}
		}
	}
	return 0;
}

static inline int igsd_defer_wakeup(struct igbinary_unserialize_data *igsd, zend_object *object) {
	// TODO: This won't be properly garbage collected if there is an OOM error, but would php terminate instead?
	RETURN_1_IF_NON_ZERO(igsd_ensure_defer_capacity(igsd));

	struct deferred_call *c = &igsd->deferred[igsd->deferred_count++];
	/* Hold a reference, an earlier __wakeup() or __unserialize() call can remove every other reference to this object. */
	GC_ADDREF(object);
	c->data.wakeup = object;
#if PHP_VERSION_ID >= 70400
	c->is_unserialize = 0;
#endif
	return 0;
}

/* igsd_defer_unserialize {{{ */
#if PHP_VERSION_ID >= 70400
static inline int igsd_defer_unserialize(struct igbinary_unserialize_data *igsd, zend_object *object, zval param) {
	RETURN_1_IF_NON_ZERO(igsd_ensure_defer_capacity(igsd));

	struct deferred_call *c = &igsd->deferred[igsd->deferred_count++];
	struct deferred_unserialize_call* call = &c->data.unserialize;
	/* Hold a reference to the object, see igsd_defer_wakeup() */
	GC_ADDREF(object);
	call->object = object;
	ZEND_ASSERT(Z_TYPE(param) == IS_ARRAY);
	call->param = param;
	c->is_unserialize = 1;
	return 0;
}
#endif
/* }}} */

/* {{{ igbinary_finish_deferred_calls
 * After all object instances were unserialized, perform the deferred calls to __wakeup() on all of the objects implementing that method.
 */
static int igbinary_finish_deferred_calls(struct igbinary_unserialize_data *igsd) {
#if PHP_VERSION_ID >= 70400 && PHP_VERSION_ID < 80000
	zval unserialize_name;
#endif
	zval wakeup_name;
	uint32_t i;
	struct deferred_call *deferred_arr;
	uint32_t deferred_count = igsd->deferred_count;
	zend_bool delayed_call_failed = 0;
	igsd->deferred_finished = 1;
	if (deferred_count == 0) { /* nothing to do */
		return 0;
	}
	deferred_arr = igsd->deferred;
#if PHP_VERSION_ID >= 70400 && PHP_VERSION_ID < 80000
	ZVAL_STRINGL(&unserialize_name, "__unserialize", sizeof("__unserialize") - 1);
#endif
	ZVAL_STRINGL(&wakeup_name, "__wakeup", sizeof("__wakeup") - 1);
	for (i = 0; i < deferred_count; i++) {
		struct deferred_call *deferred = &deferred_arr[i];
#if PHP_VERSION_ID >= 70400
		if (deferred->is_unserialize) {
			struct deferred_unserialize_call *unserialize_call = &deferred->data.unserialize;
			zend_object *const obj = unserialize_call->object;
			ZEND_ASSERT(Z_TYPE(unserialize_call->param) == IS_ARRAY);

			if (!delayed_call_failed) {
#if PHP_VERSION_ID >= 80000
				/* Copy the parameter for __unserialize so that changes in __unserialize won't mutate the original. */
				// ZVAL_COPY(&param, &unserialize_call->param);
#if PHP_VERSION_ID >= 80600
				/* Let __unserialize() overwrite the defaults of readonly properties */
				zend_object_set_properties_reinitable(obj, true);
#endif
				BG(serialize_lock)++;
				zend_call_known_instance_method_with_1_params(
					obj->ce->__unserialize, obj, NULL, &unserialize_call->param);
				if (EG(exception)) {
					delayed_call_failed = 1;
					GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
				}
				BG(serialize_lock)--;
#if PHP_VERSION_ID >= 80600
				zend_object_set_properties_reinitable(obj, false);
#endif
#else
				zval retval;
				zval zv;
				ZVAL_OBJ(&zv, obj);
				/* Copy the parameter for __unserialize so that changes in __unserialize won't mutate the original. */
				// ZVAL_COPY(&param, &unserialize_call->param);
				BG(serialize_lock)++;
				if (call_user_function(CG(function_table), &zv, &unserialize_name, &retval, 1, &unserialize_call->param) == FAILURE || Z_ISUNDEF(retval))
				{
					delayed_call_failed = 1;
					GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
				}
				BG(serialize_lock)--;
				zval_ptr_dtor(&retval);
#endif
			} else {
				GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
			}

			zval_ptr_dtor(&unserialize_call->param);
			/* Release the reference taken by igsd_defer_unserialize() */
			OBJ_RELEASE(obj);
		} else
#endif
		{
			zend_object *obj = deferred->data.wakeup;
			if (!delayed_call_failed) {
				zval retval; /* return value of __wakeup */
				zval rval;
				int call_result;
				ZVAL_OBJ(&rval, obj);
				BG(serialize_lock)++;
				call_result = call_user_function(CG(function_table), &rval, &wakeup_name, &retval, 0, 0);
				BG(serialize_lock)--;
				if (UNEXPECTED(call_result == FAILURE || Z_ISUNDEF(retval))) {
					delayed_call_failed = 1;
					GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
				}
				zval_ptr_dtor(&retval);
			} else {
				GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
			}
			/* Release the reference taken by igsd_defer_wakeup() */
			OBJ_RELEASE(obj);
		}
	}
	zval_ptr_dtor_str(&wakeup_name);
#if PHP_VERSION_ID >= 70400 && PHP_VERSION_ID < 80000
	zval_ptr_dtor_str(&unserialize_name);
#endif
	return delayed_call_failed;
}
/* }}} */
/* }}} */

/* {{{ igsd_ensure_deferred_dtor_capacity(struct igbinary_serialize_data *igsd) */
static inline int igsd_ensure_deferred_dtor_capacity(struct deferred_dtor_tracker *tracker) {
	if (tracker->count >= tracker->capacity) {
		if (tracker->capacity == 0) {
			tracker->capacity = 2;
			tracker->zvals = emalloc(sizeof(tracker->zvals[0]) * tracker->capacity);
		} else {
			tracker->capacity *= 2;
			zval *old_deferred_dtor = tracker->zvals;
			tracker->zvals = erealloc(old_deferred_dtor, sizeof(tracker->zvals[0]) * tracker->capacity);
			if (UNEXPECTED(tracker->zvals == NULL)) {
				tracker->zvals = old_deferred_dtor;
				return 1;
			}
		}
	}
	return 0;
}
/* }}} */

/* {{{ free_deferred_dtors(struct deferred_dtor_tracker *tracker) */
static zend_always_inline void free_deferred_dtors(struct deferred_dtor_tracker *tracker) {
	zval *const zvals = tracker->zvals;
	if (zvals) {
		const size_t n = tracker->count;
		size_t i;
		for (i = 0; i < n; i++) {
			/* fprintf(stderr, "freeing i=%d id=%d refcount=%d\n", (int)i, (int)Z_OBJ_HANDLE(zvals[i]), (int)Z_REFCOUNT(zvals[i])); */
			zval_ptr_dtor(&zvals[i]);
		}
		efree(zvals);
	}
}
/* }}} */

/* {{{ igsd_addref_and_defer_dtor(struct igbinary_serialize_data *igsd, zval *z) */
static zend_always_inline int igsd_addref_and_defer_dtor(struct deferred_dtor_tracker *tracker, zval *z) {
	if (!Z_REFCOUNTED_P(z)) {
		return 0;
	}
	if (UNEXPECTED(igsd_ensure_deferred_dtor_capacity(tracker))) {
		return 1;
	}

	ZEND_ASSERT(Z_REFCOUNT_P(z) >= 1);  /* Expect that there were references at the time this was serialized */
	ZVAL_COPY(&tracker->zvals[tracker->count++], z);  /* Copy and increase reference count */
	return 0;
}
/* }}} */
/* {{{ igsd_defer_dtor(struct igbinary_serialize_data *igsd, zval *z) */
static inline int igsd_defer_dtor(struct deferred_dtor_tracker *tracker, zval *z) {
	if (!Z_REFCOUNTED_P(z)) {
		return 0;
	}
	if (igsd_ensure_deferred_dtor_capacity(tracker)) {
		return 1;
	}

	ZEND_ASSERT(Z_REFCOUNT_P(z) >= 1);  /* Expect that there were references at the time this was serialized */
	ZVAL_COPY_VALUE(&tracker->zvals[tracker->count++], z);  /* Copy without increasing reference count */
	return 0;
}
/* }}} */
/* {{{ int igbinary_serialize(uint8_t**, size_t*, zval*) */
IGBINARY_API int igbinary_serialize(uint8_t **ret, size_t *ret_len, zval *z) {
	return igbinary_serialize_ex(ret, ret_len, z, NULL);
}
/* }}} */
/* {{{ int igbinary_serialize_ex(uint8_t**, size_t*, zval*, igbinary_memory_manager*) */
/**
 * Serializes data, and writes the allocated byte buffer into ret and the buffer's length into ret_len.
 * @param ret output parameter
 * @param ret_len length of byte buffer ret
 * @param z the zval (data) to serialize
 * @param memory_manager (nullable) the memory manager to use for allocating/reallocating the buffer of serialized data. Used by extensions such as APCu
 * @return 0 on success, 1 on failure
 */
IGBINARY_API int igbinary_serialize_ex(uint8_t **ret, size_t *ret_len, zval *z, struct igbinary_memory_manager *memory_manager) {
	struct igbinary_serialize_data igsd;
	uint8_t *tmpbuf;
	int return_code;
	// While we can't get passed references through the PHP_FUNCTIONs igbinary declares, third party code can invoke igbinary's methods with references.
	// See https://github.com/php-memcached-dev/php-memcached/issues/326
	if (UNEXPECTED(Z_TYPE_P(z) == IS_INDIRECT)) {
		z = Z_INDIRECT_P(z);
	}
	ZVAL_DEREF(z);

	if (UNEXPECTED(igbinary_serialize_data_init(&igsd, Z_TYPE_P(z) != IS_OBJECT && Z_TYPE_P(z) != IS_ARRAY))) {
		zend_error(E_WARNING, "igbinary_serialize: cannot init igsd");
		return 1;
	}

	igbinary_serialize_header(&igsd);
	return_code = 0;

	if (UNEXPECTED(igbinary_serialize_zval(&igsd, z) != 0)) {
		return_code = 1;
		goto cleanup;
	}

	/* Explicit null termination */
	/* TODO: Stop doing this in the next major version, serialized data can contain nulls in the middle and callers should check length  */
	if (UNEXPECTED(igbinary_serialize8(&igsd, 0) != 0)) {
		return_code = 1;
		goto cleanup;
	}

	/* shrink buffer to the real length, ignore errors */
	if (UNEXPECTED(memory_manager)) {
		tmpbuf = memory_manager->alloc(igsd.buffer_size, memory_manager->context);
		if (tmpbuf != NULL) {
			memcpy(tmpbuf, igsd.buffer, igsd.buffer_size);
		}

		if (tmpbuf == NULL) {
			return_code = 1;
			goto cleanup;
		}
		*ret = tmpbuf;
		*ret_len = igsd.buffer_size - 1;
	} else {
		/* Set return values */
		*ret_len = igsd.buffer_size - 1;
		*ret = igsd.buffer;
		igsd.buffer = NULL;
	}

cleanup:
	igbinary_serialize_data_deinit(&igsd);
	return return_code;
}
/* }}} */
/* {{{ int igbinary_unserialize(const uint8_t *, size_t, zval *) */
/**
 * Unserializes the data into z
 * @param buf the read-only buffer with the serialized data
 * @param buf_len the length of that buffer.
 * @param z output parameter. Will contain the unserialized value(zval).
 * @return 0 on success, 1 on failure
 */
IGBINARY_API int igbinary_unserialize(const uint8_t *buf, size_t buf_len, zval *z) {
	return igbinary_unserialize_with_options(buf, buf_len, z, NULL, -1);
}
/* }}} */
/* {{{ igbinary_unserialize_with_options */
/**
 * @param allowed_classes lowercase names of the classes that can be instantiated, or NULL for all classes
 * @param max_depth maximum depth of nested arrays and objects, or -1 to use the unserialize_max_depth ini setting
 */
static int igbinary_unserialize_with_options(const uint8_t *buf, size_t buf_len, zval *z, HashTable *allowed_classes, zend_long max_depth) {
	struct igbinary_unserialize_data igsd;
	int ret = 0;

	ZVAL_NULL(z);
	if (UNEXPECTED(igbinary_unserialize_data_init(&igsd) != 0)) {
		return 1;
	}
	igsd.allowed_classes = allowed_classes;
	if (max_depth >= 0) {
		igsd.max_depth = max_depth;
	}

	igsd.buffer = buf;
	igsd.buffer_ptr = buf;
	igsd.buffer_end = buf + buf_len;

	if (UNEXPECTED(igbinary_unserialize_header(&igsd))) {
		ret = 1;
		goto cleanup;
	}

	if (UNEXPECTED(igbinary_unserialize_zval(&igsd, z, WANT_CLEAR))) {
		ret = 1;
		goto cleanup;
	}
	if (Z_REFCOUNTED_P(z)) {
#if PHP_VERSION_ID >= 70200
		zend_refcounted *ref = Z_COUNTED_P(z);
		gc_check_possible_root(ref);
#else
		gc_check_possible_root(z);
#endif
	}

	if (UNEXPECTED(igsd.buffer_ptr < igsd.buffer_end)) {
		// https://github.com/igbinary/igbinary/issues/64
		zend_error(E_WARNING, "igbinary_unserialize: received more data to unserialize than expected");
		ret = 1;
		goto cleanup;
	}

	if (UNEXPECTED(igbinary_finish_deferred_calls(&igsd))) {
		ret = 1;
		goto cleanup;
	}
cleanup:
	igbinary_unserialize_data_deinit(&igsd);

	if (UNEXPECTED(ret)) {
		/* Release the partially unserialized value after igbinary_unserialize_data_deinit() prevented calls to the destructors of objects that weren't woken up */
		zval_ptr_dtor(z);
		ZVAL_NULL(z);
	}

	return ret;
}
/* }}} */
/* {{{ igbinary_parse_unserialize_options */
/** Validates the options of igbinary_unserialize(). Mirrors php_unserialize_with_options() in ext/standard/var.c. */
static int igbinary_parse_unserialize_options(HashTable *options, HashTable **allowed_classes, zend_long *max_depth) {
	HashTable *class_hash = NULL;
	zval *classes = zend_hash_str_find(options, "allowed_classes", sizeof("allowed_classes") - 1);
	zval *depth = zend_hash_str_find(options, "max_depth", sizeof("max_depth") - 1);

	if (classes != NULL) {
		ZVAL_DEREF(classes);
		if (Z_TYPE_P(classes) != IS_ARRAY && Z_TYPE_P(classes) != IS_TRUE && Z_TYPE_P(classes) != IS_FALSE) {
			zend_type_error("igbinary_unserialize(): Option \"allowed_classes\" must be of type array|bool, %s given", igbinary_zval_value_name(classes));
			return FAILURE;
		}
		if (Z_TYPE_P(classes) != IS_TRUE) {
			ALLOC_HASHTABLE(class_hash);
			zend_hash_init(class_hash, Z_TYPE_P(classes) == IS_ARRAY ? zend_hash_num_elements(Z_ARRVAL_P(classes)) : 0, NULL, NULL, 0);
		}
		if (Z_TYPE_P(classes) == IS_ARRAY) {
			zval *entry;
			ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(classes), entry) {
				zend_string *name, *lcname;

				ZVAL_DEREF(entry);
				if (UNEXPECTED(Z_TYPE_P(entry) != IS_STRING && Z_TYPE_P(entry) != IS_OBJECT)) {
					zend_type_error("igbinary_unserialize(): Option \"allowed_classes\" must be an array of class names, %s given", igbinary_zval_value_name(entry));
					goto failure;
				}
#if PHP_VERSION_ID >= 80000
				name = zval_try_get_string(entry);
				if (UNEXPECTED(name == NULL)) {
					goto failure;
				}
#else
				name = zval_get_string(entry);
				if (UNEXPECTED(EG(exception))) {
					zend_string_release(name);
					goto failure;
				}
#endif
				if (UNEXPECTED(!igbinary_is_valid_class_name(name))) {
					igbinary_value_error("igbinary_unserialize(): Option \"allowed_classes\" must be an array of class names, \"%s\" given", ZSTR_VAL(name));
					zend_string_release(name);
					goto failure;
				}
				lcname = zend_string_tolower(name);
				zend_hash_add_empty_element(class_hash, lcname);
				zend_string_release(lcname);
				zend_string_release(name);
			} ZEND_HASH_FOREACH_END();
		}
	}

	if (depth != NULL) {
		ZVAL_DEREF(depth);
		if (Z_TYPE_P(depth) != IS_LONG) {
			zend_type_error("igbinary_unserialize(): Option \"max_depth\" must be of type int, %s given", igbinary_zval_value_name(depth));
			goto failure;
		}
		if (Z_LVAL_P(depth) < 0) {
			igbinary_value_error("igbinary_unserialize(): Option \"max_depth\" must be greater than or equal to 0");
			goto failure;
		}
		*max_depth = Z_LVAL_P(depth);
	}

	*allowed_classes = class_hash;
	return SUCCESS;

failure:
	if (class_hash != NULL) {
		zend_hash_destroy(class_hash);
		FREE_HASHTABLE(class_hash);
	}
	return FAILURE;
}
/* }}} */
/* {{{ proto mixed igbinary_unserialize(string value, array options = []) */
/**
 * @see igbinary.php for more detailed API documentation.
 */
PHP_FUNCTION(igbinary_unserialize) {
	char *string = NULL;
	size_t string_len;
	HashTable *options = NULL;
	HashTable *allowed_classes = NULL;
	zend_long max_depth = -1;

	if (zend_parse_parameters(ZEND_NUM_ARGS(), "s|h", &string, &string_len, &options) == FAILURE) {
		RETURN_NULL();
	}

	if (options != NULL && igbinary_parse_unserialize_options(options, &allowed_classes, &max_depth) == FAILURE) {
		RETURN_NULL();
	}

	if (string_len <= 0) {
		RETVAL_FALSE;
	} else {
		/* return_value is null on failure */
		igbinary_unserialize_with_options((uint8_t *)string, string_len, return_value, allowed_classes, max_depth);
	}

	if (allowed_classes != NULL) {
		zend_hash_destroy(allowed_classes);
		FREE_HASHTABLE(allowed_classes);
	}
}
/* }}} */
/* {{{ proto mixed igbinary_serialize(string value) */
/**
 * @see igbinary.php for more detailed API documentation.
 */
PHP_FUNCTION(igbinary_serialize) {
	zval *z;
	uint8_t *string;
	size_t string_len;

	if (zend_parse_parameters(ZEND_NUM_ARGS(), "z", &z) == FAILURE) {
		RETURN_NULL();
	}

	if (igbinary_serialize(&string, &string_len, z) != 0) {
		RETURN_NULL();
	}

	RETVAL_STRINGL((char *)string, string_len);
	efree(string);
}
/* }}} */
#if HAVE_PHP_SESSION
/* {{{ Serializer encode function */
/**
 * This provides a serializer encode function for PHP's session module (using igbinary),
 * if igbinary was compiled with session support.
 *
 * Session support has to be statically compiled into php to use igbinary,
 * due to the lack of a cross-platform way to register a session serializer/unserializer
 * when the session module isn't available.
 */
PS_SERIALIZER_ENCODE_FUNC(igbinary)
{
	zend_string *result;
	struct igbinary_serialize_data igsd;

#if PHP_VERSION_ID < 80200
	zval *http_session_vars = &(PS(http_session_vars));
#endif
	if (Z_ISREF_P(http_session_vars)) {
		http_session_vars = Z_REFVAL_P(http_session_vars);
	}
	if (igbinary_serialize_data_init(&igsd, false)) {
		zend_error(E_WARNING, "igbinary_serialize: cannot init igsd");
		return ZSTR_EMPTY_ALLOC();
	}

	igbinary_serialize_header(&igsd);

	/** We serialize the passed in array of session_var (including the empty array, for #231) */
	/** the same way we would serialize a regular array. */
	/** The corresponding PS_SERIALIZER_DECODE_FUNC will unserialize the array and individually add the session variables. */
	if (igbinary_serialize_array(&igsd, http_session_vars, false, false, true) != 0) {
		zend_error(E_WARNING, "igbinary_serialize: cannot serialize session variables");
		result = ZSTR_EMPTY_ALLOC();
	} else {
		/* Copy the buffer to a new zend_string */
		result = zend_string_init((const char *)igsd.buffer, igsd.buffer_size, 0);
	}

	igbinary_serialize_data_deinit(&igsd);

	return result;
}
/* }}} */
/* {{{ Serializer decode function */
/**
 * This provides a serializer decode function for PHP's session module (using igbinary),
 * if igbinary was compiled with session support.
 *
 * Session support has to be statically compiled into php to use igbinary,
 * due to the lack of a cross-platform way to register a session serializer/unserializer
 * when the session module isn't available.
 *
 * This is similar to PS_SERIALIZER_DECODE_FUNC(php) from ext/session/session.c
 */
PS_SERIALIZER_DECODE_FUNC(igbinary) {
	HashTable *tmp_hash;
	zval z;
	zval *d;
	zend_string *key;

	if (!val || vallen == 0) {
		return SUCCESS;
	}

	/** The serializer serialized the session variables as an array. So, we unserialize that array. */
	/** We then iterate over the array to set the individual session variables (managing the reference counts), then free the original array. */
	/* Like igbinary_unserialize(), this rejects trailing data after the array. */
	ZVAL_UNDEF(&z);
	if (UNEXPECTED(igbinary_unserialize((const uint8_t *)val, vallen, &z))) {
		/* Release whatever was partially unserialized before the failure. */
		zval_ptr_dtor(&z);
		return FAILURE;
	}

	/* Validate that this is of the correct data type */
	if (Z_TYPE(z) != IS_ARRAY) {
		zval_ptr_dtor(&z);
		return FAILURE;
	}

	tmp_hash = Z_ARRVAL(z);
	if (tmp_hash == NULL) {
		zval_ptr_dtor(&z);
		return FAILURE;
	}

	ZEND_HASH_FOREACH_STR_KEY_VAL(tmp_hash, key, d) {
		if (key == NULL) {  /* array key is a number, how? Skip it. */
			/* ??? */
			continue;
		}

		if (php_set_session_var(key, d, NULL)) { /* Added to session successfully */
			/* Refcounted types such as arrays, objects, references need to have references incremented manually, so that zval_ptr_dtor doesn't clean up pointers they include. */
			/* Non-refcounted types have the data copied. */
			Z_TRY_ADDREF_P(d);
		}
	} ZEND_HASH_FOREACH_END();

	zval_ptr_dtor(&z);

	return SUCCESS;
}
/* }}} */
#endif /* HAVE_PHP_SESSION */

#if defined(HAVE_APCU_SUPPORT)
/* {{{ apc_serialize function */
static int APC_SERIALIZER_NAME(igbinary) ( APC_SERIALIZER_ARGS ) {
	(void)config;

	if (igbinary_serialize(buf, buf_len, (zval *)value) == 0) {
		/* flipped semantics - We return 1 to indicate success to APCu (and 0 for failure) */
		return 1;
	}
	return 0;
}
/* }}} */
/* {{{ apc_unserialize function */
static int APC_UNSERIALIZER_NAME(igbinary) ( APC_UNSERIALIZER_ARGS ) {
	(void)config;

	if (igbinary_unserialize(buf, buf_len, value) == 0) {
		/* flipped semantics - We return 1 to indicate success to APCu (and 0 for failure) */
		return 1;
	}
	/* Failed. free return value */
	zval_ptr_dtor(value);
	ZVAL_NULL(value); /* and replace the incomplete value with null just in case APCu uses it in the future */
	return 0;
}
/* }}} */
#endif

/* {{{ igbinary_serialize_data_init */
/**
 * Allocates data structures needed by igbinary_serialize_data,
 * and sets properties of igsd to their defaults.
 * @param igsd the struct to initialize
 * @param scalar true if the data being serialized is a scalar
 * @param memory_manager optional override of the memory manager
 */
inline static int igbinary_serialize_data_init(struct igbinary_serialize_data *igsd, bool scalar) {
	void *buffer = emalloc(32);
	if (UNEXPECTED(buffer == NULL)) {
		return 1;
	}
	igsd->buffer_size = 0;
	igsd->buffer_capacity = 32;
	igsd->string_count = 0;
	igsd->buffer = buffer;
	igsd->scalar = scalar;
	igsd->has_objects_as_null = false;
	if (scalar) {
		igsd->compact_strings = 0;
	} else {
		hash_si_init(&igsd->strings, 16);
		hash_si_ptr_init(&igsd->references, 16);
		igsd->references_id = 0;
		igsd->compact_strings = (bool)IGBINARY_G(compact_strings);
		igsd->deferred_dtor_tracker.zvals = NULL;
		igsd->deferred_dtor_tracker.count = 0;
		igsd->deferred_dtor_tracker.capacity = 0;
	}

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_data_deinit */
/** Deinits igbinary_serialize_data, freeing the allocated data structures. */
inline static void igbinary_serialize_data_deinit(struct igbinary_serialize_data *igsd) {
	bool scalar = igsd->scalar;
	if (igsd->buffer) {
		efree(igsd->buffer);
	}

	if (!scalar) {
		hash_si_deinit(&igsd->strings);
		hash_si_ptr_deinit(&igsd->references);
		free_deferred_dtors(&igsd->deferred_dtor_tracker);
	}
}
/* }}} */
/* {{{ igbinary_serialize_header */
/** Serializes header ("\x00\x00\x00\x02"). */
inline static void igbinary_serialize_header(struct igbinary_serialize_data *igsd) {
	uint8_t* append_buffer = igsd->buffer;
	ZEND_ASSERT(igsd->buffer_size == 0);
	ZEND_ASSERT(igsd->buffer_capacity >= 4);
	append_buffer[0] = 0;
	append_buffer[1] = 0;
	append_buffer[2] = 0;
	append_buffer[3] = IGBINARY_FORMAT_VERSION;
	igsd->buffer_size = 4;
}
/* }}} */
static int igbinary_raise_capacity(struct igbinary_serialize_data *igsd, size_t size) {
	do {
		igsd->buffer_capacity *= 2;
	} while (igsd->buffer_size + size >= igsd->buffer_capacity);

	uint8_t *const old_buffer = igsd->buffer;
	igsd->buffer = erealloc(old_buffer, igsd->buffer_capacity);
	if (UNEXPECTED(igsd->buffer == NULL)) {
		/* We failed to allocate a larger buffer for the result. Free the memory used for the original buffer. */
		efree(old_buffer);
		return 1;
	}

	return 0;
}
/* {{{ igbinary_serialize_resize */
/** Expands igbinary_serialize_data if necessary. */
zend_always_inline static int igbinary_serialize_resize(struct igbinary_serialize_data *igsd, size_t size) {
	if (igsd->buffer_size + size < igsd->buffer_capacity) {
		return 0;
	}

	return igbinary_raise_capacity(igsd, size);
}
/* }}} */
/* {{{ igbinary_serialize8 */
/** Serialize 8bit value. */
zend_always_inline static int igbinary_serialize8(struct igbinary_serialize_data *igsd, uint8_t i) {
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 1));

	igsd->buffer[igsd->buffer_size++] = i;
	return 0;
}
/* }}} */
/* {{{ igbinary_serialize16 */
/** Serialize 16bit value. */
zend_always_inline static int igbinary_serialize16(struct igbinary_serialize_data *igsd, uint16_t i) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 2));

	append_buffer = &igsd->buffer[igsd->buffer_size];
	append_buffer[0] = (uint8_t)(i >> 8 & 0xff);
	append_buffer[1] = (uint8_t)(i & 0xff);
	igsd->buffer_size += 2;

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize32 */
/** Serialize 32bit value. */
zend_always_inline static int igbinary_serialize32(struct igbinary_serialize_data *igsd, uint32_t i) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 4));

	append_buffer = &igsd->buffer[igsd->buffer_size];
	append_buffer[0] = (uint8_t)(i >> 24 & 0xff);
	append_buffer[1] = (uint8_t)(i >> 16 & 0xff);
	append_buffer[2] = (uint8_t)(i >> 8 & 0xff);
	append_buffer[3] = (uint8_t)(i & 0xff);
	igsd->buffer_size += 4;

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize64 */
/** Serialize 64bit value. */
zend_always_inline static int igbinary_serialize64(struct igbinary_serialize_data *igsd, uint64_t i) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 8));

	append_buffer = &igsd->buffer[igsd->buffer_size];
	append_buffer[0] = (uint8_t)(i >> 56 & 0xff);
	append_buffer[1] = (uint8_t)(i >> 48 & 0xff);
	append_buffer[2] = (uint8_t)(i >> 40 & 0xff);
	append_buffer[3] = (uint8_t)(i >> 32 & 0xff);
	append_buffer[4] = (uint8_t)(i >> 24 & 0xff);
	append_buffer[5] = (uint8_t)(i >> 16 & 0xff);
	append_buffer[6] = (uint8_t)(i >> 8 & 0xff);
	append_buffer[7] = (uint8_t)(i & 0xff);
	igsd->buffer_size += 8;

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize8 */
/** Serialize 8bit value + 8bit value. */
zend_always_inline static int igbinary_serialize8_and_8(struct igbinary_serialize_data *igsd, uint8_t i, uint8_t v) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 2));
	append_buffer = &igsd->buffer[igsd->buffer_size];

	append_buffer[0] = i;
	append_buffer[1] = v;
	igsd->buffer_size += 2;
	return 0;
}
/* }}} */
/** Serialize 8bit value + 16bit value. */
zend_always_inline static int igbinary_serialize8_and_16(struct igbinary_serialize_data *igsd, uint8_t i, uint16_t v) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 3));
	append_buffer = &igsd->buffer[igsd->buffer_size];

	append_buffer[0] = i;
	append_buffer[1] = (uint8_t)(v >> 8 & 0xff);
	append_buffer[2] = (uint8_t)(v & 0xff);
;
	igsd->buffer_size += 3;
	return 0;
}
/* }}} */
/** Serialize 8bit value + 32bit value. */
zend_always_inline static int igbinary_serialize8_and_32(struct igbinary_serialize_data *igsd, uint8_t i, uint32_t v) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 5));
	append_buffer = &igsd->buffer[igsd->buffer_size];

	append_buffer[0] = i;
	append_buffer[1] = (uint8_t)(v >> 24 & 0xff);
	append_buffer[2] = (uint8_t)(v >> 16 & 0xff);
	append_buffer[3] = (uint8_t)(v >> 8 & 0xff);
	append_buffer[4] = (uint8_t)(v & 0xff);
;
	igsd->buffer_size += 5;
	return 0;
}
/* }}} */
/** Serialize 8bit value + 64bit value. */
inline static int igbinary_serialize8_and_64(struct igbinary_serialize_data *igsd, uint8_t i, uint64_t v) {
	uint8_t *append_buffer;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, 9));
	append_buffer = &igsd->buffer[igsd->buffer_size];

	append_buffer[0] = i;
	append_buffer[1] = (uint8_t)(v >> 56 & 0xff);
	append_buffer[2] = (uint8_t)(v >> 48 & 0xff);
	append_buffer[3] = (uint8_t)(v >> 40 & 0xff);
	append_buffer[4] = (uint8_t)(v >> 32 & 0xff);
	append_buffer[5] = (uint8_t)(v >> 24 & 0xff);
	append_buffer[6] = (uint8_t)(v >> 16 & 0xff);
	append_buffer[7] = (uint8_t)(v >> 8 & 0xff);
	append_buffer[8] = (uint8_t)(v & 0xff);
;
	igsd->buffer_size += 9;
	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_null */
/** Serializes null. */
inline static int igbinary_serialize_null(struct igbinary_serialize_data *igsd) {
	return igbinary_serialize8(igsd, igbinary_type_null);
}
/* }}} */
/* {{{ igbinary_serialize_bool */
/** Serializes bool. */
inline static int igbinary_serialize_bool(struct igbinary_serialize_data *igsd, int b) {
	return igbinary_serialize8(igsd, (uint8_t)(b ? igbinary_type_bool_true : igbinary_type_bool_false));
}
/* }}} */
/* {{{ igbinary_serialize_long */
/** Serializes zend_long. */
inline static int igbinary_serialize_long(struct igbinary_serialize_data *igsd, zend_long l) {
	const bool p = l >= 0;
	// k is the absolute value of l
	const zend_ulong k = p ? (zend_ulong)l : -(zend_ulong)l;

	if (k <= 0xff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd,
			p ? igbinary_type_long8p : igbinary_type_long8n,
			(uint8_t)k
		));
	} else if (k <= 0xffff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd,
			p ? igbinary_type_long16p : igbinary_type_long16n,
			(uint16_t)k
		));
#if SIZEOF_ZEND_LONG == 8
	} else if (k <= 0xffffffff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd,
			p ? igbinary_type_long32p : igbinary_type_long32n,
			(uint32_t)k
		));
	} else {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_64(igsd,
			p ? igbinary_type_long64p : igbinary_type_long64n,
			(uint64_t)k
		));
	}
#elif SIZEOF_ZEND_LONG == 4
	} else {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd,
			p ? igbinary_type_long32p : igbinary_type_long32n,
			(uint32_t)k
		));
	}
#else
#error "Strange sizeof(zend_long)."
#endif

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_double */
/** Serializes double. */
inline static int igbinary_serialize_double(struct igbinary_serialize_data *igsd, double d) {
	union {
		double d;
		uint64_t u;
	} u;

	u.d = d;

	return igbinary_serialize8_and_64(igsd, igbinary_type_double, u.u);
}
/* }}} */
/* {{{ igbinary_serialize_string */
/**
 * Serializes string.
 *
 * When compact_strings is true,
 * this will serialize the string as igbinary_type_string* (A length followed by a character array) the first time,
 * and serialize subsequent references to the same string as igbinary_type_string_id*.
 *
 * When compact_strings is false, this will always serialize the string as a character array.
 * compact_strings speeds up serialization, but slows down serialization and uses more space to represent the serialization.
 *
 * Serializes each string once.
 * After first time uses pointers (igbinary_type_string_id*) instead of igbinary_type_string*.
 */
inline static int igbinary_serialize_string(struct igbinary_serialize_data *igsd, zend_string *s) {
	const size_t len = ZSTR_LEN(s);
	if (len == 0) {
		/* The empty string is always serialized as igbinary_serialize_string (1 byte instead of 2) */
		return igbinary_serialize8(igsd, igbinary_type_string_empty);
	}

	if (!igsd->scalar && igsd->compact_strings) {
		struct hash_si_result result = hash_si_find_or_insert(&igsd->strings, s, igsd->string_count);
		if (result.code == hash_si_code_exists) {
			uint32_t value = result.value;
			if (value <= 0xff) {
				RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, (uint8_t)igbinary_type_string_id8, (uint8_t)value));
			} else if (value <= 0xffff) {
				RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, (uint8_t)igbinary_type_string_id16, (uint16_t)value));
			} else {
				RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, (uint8_t)igbinary_type_string_id32, value));
			}
			return 0;
		} else if (EXPECTED(result.code == hash_si_code_inserted)) {
			/* Fall through to igbinary_serialize_chararray */
		} else {
			return 1;  /* Failed to allocate copy of string */
		}
	}

	igsd->string_count++; /* A new string is being serialized - update count so that duplicate class names can be used. */
	if (UNEXPECTED(igsd->string_count == 0)) {
		zend_error(E_WARNING, "igbinary_serialize: Saw too many strings");
		return 1;
	}
	return igbinary_serialize_chararray(igsd, ZSTR_VAL(s), len);
}
/* }}} */

#if SIZEOF_SIZE_T > 4
static ZEND_COLD zend_never_inline int igbinary_serialize_extremely_long_chararray(struct igbinary_serialize_data *igsd, const char *s, size_t len) {
	RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, len + 9));
	uint8_t *append_buffer = &igsd->buffer[igsd->buffer_size];
	append_buffer[0] = igbinary_type_string64;
	append_buffer[1] = (uint8_t)(len >> 56 & 0xff);
	append_buffer[2] = (uint8_t)(len >> 48 & 0xff);
	append_buffer[3] = (uint8_t)(len >> 40 & 0xff);
	append_buffer[4] = (uint8_t)(len >> 32 & 0xff);
	append_buffer[5] = (uint8_t)(len >> 24 & 0xff);
	append_buffer[6] = (uint8_t)(len >> 16 & 0xff);
	append_buffer[7] = (uint8_t)(len >> 8 & 0xff);
	append_buffer[8] = (uint8_t)(len & 0xff);

	memcpy(append_buffer + 9, s, len);
	igsd->buffer_size += 9 + len;

	return 0;
}
#endif

/* {{{ igbinary_serialize_chararray */
/** Serializes string data as the type followed by the length followed by the raw character array. */
inline static int igbinary_serialize_chararray(struct igbinary_serialize_data *igsd, const char *s, size_t len) {
	uint8_t *append_buffer;
	int offset;
	if (len <= 0xff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, len + 2));
		append_buffer = &igsd->buffer[igsd->buffer_size];
		append_buffer[0] = igbinary_type_string8;
		append_buffer[1] = len;
		offset = 2;
	} else if (len <= 0xffff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, len + 3));
		append_buffer = &igsd->buffer[igsd->buffer_size];
		append_buffer[0] = igbinary_type_string16;
		append_buffer[1] = (uint8_t)(len >> 8 & 0xff);
		append_buffer[2] = (uint8_t)(len & 0xff);
		offset = 3;
	} else {
#if SIZEOF_SIZE_T > 4
		if (UNEXPECTED(len > 0xffffffff)) {
			return igbinary_serialize_extremely_long_chararray(igsd, s, len);
		}
#endif
		RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, len + 5));
		append_buffer = &igsd->buffer[igsd->buffer_size];
		append_buffer[0] = igbinary_type_string32;
		append_buffer[1] = (uint8_t)(len >> 24 & 0xff);
		append_buffer[2] = (uint8_t)(len >> 16 & 0xff);
		append_buffer[3] = (uint8_t)(len >> 8 & 0xff);
		append_buffer[4] = (uint8_t)(len & 0xff);
		offset = 5;
	}

	memcpy(append_buffer + offset, s, len);
	igsd->buffer_size += offset + len;

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_scalar_or_zval */
/** Serializes scalar values without the recursion checks and dispatch overhead of igbinary_serialize_zval(). */
static zend_always_inline int igbinary_serialize_scalar_or_zval(struct igbinary_serialize_data *igsd, zval *z) {
	switch (Z_TYPE_P(z)) {
		case IS_STRING:
			return igbinary_serialize_string(igsd, Z_STR_P(z));
		case IS_LONG:
			return igbinary_serialize_long(igsd, Z_LVAL_P(z));
		case IS_DOUBLE:
			return igbinary_serialize_double(igsd, Z_DVAL_P(z));
		case IS_TRUE:
			return igbinary_serialize_bool(igsd, 1);
		case IS_FALSE:
			return igbinary_serialize_bool(igsd, 0);
		case IS_NULL:
			return igbinary_serialize_null(igsd);
		default:
			return igbinary_serialize_zval(igsd, z);
	}
}
/* }}} */
/* {{{ igbinary_serialize_array */
/**
 * Serializes an array's or object's inner properties.
 * If properties or keys are unexpectedly added (e.g. by __sleep() or serialize() elsewhere), this will skip serializing them.
 * If properties or keys are unexpectedly removed, this will add igbinary_type_null as padding for the corresponding entries.
 */
inline static int igbinary_serialize_array(struct igbinary_serialize_data *igsd, zval *z, bool object, bool incomplete_class, bool serialize_props) {
	/* If object=true: z is IS_OBJECT */
	/* If object=false: z is either IS_ARRAY, or IS_REFERENCE pointing to an IS_ARRAY. */
	HashTable *h;
	/* At the time of writing, struct _zend_array had uint32_t nNumOfElements */
	uint32_t n;
	zval *d;
	zval *z_original;
	HashTable *h_held = NULL;

	zend_string *key;
	zend_long key_index;

	z_original = z;
	ZVAL_DEREF(z);

	ZEND_ASSERT((!object || !serialize_props) && (object || !incomplete_class));

	/* hash */
	if (object) {
		h = zend_get_properties_for(z, ZEND_PROP_PURPOSE_SERIALIZE);
		n = h ? zend_hash_num_elements(h) : 0;
		/* incomplete class magic member */

		if (incomplete_class && n > 0) {
			--n;
		}
	} else {
		h = Z_ARRVAL_P(z);
		n = zend_hash_num_elements(h);
		/* if it is an array or a reference to an array, then add a reference unique to that **reference** to that array */
		if (serialize_props) {
			int ref_ser = igbinary_serialize_array_ref(igsd, z_original, false);
			if (ref_ser != 2) {
				/* 1 means out of memory or error, 0 means this already exists, 2 means this is new. */
				return ref_ser;
			}
		}
	}

	if (n <= 0xff) {
		FAIL_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, igbinary_type_array8, (uint8_t)n));

		if (n == 0) {
			if (object) {
				zend_release_properties(h);
			}
			return 0;
		}
	} else if (n <= 0xffff) {
		FAIL_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, igbinary_type_array16, (uint16_t)n));
	} else {
		FAIL_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, igbinary_type_array32, n));
	}

	/* Hold a reference to the array while walking it, like serialize() does:
	 * a hook (__serialize, __sleep, Serializable::serialize) that appends to it
	 * through a PHP reference must separate it instead of reallocating it in place. */
	if (!object && Z_REFCOUNTED_P(z)) {
		h_held = h;
		GC_ADDREF(h_held);
	}

	/* serialize properties. */
	ZEND_HASH_FOREACH_KEY_VAL(h, key_index, key, d) {
		/* skip magic member in incomplete classes */
		/* Match it exactly and permit null bytes in the middle so that the counts will match. */
		if (incomplete_class && zend_string_equals_literal(key, MAGIC_MEMBER)) {
			continue;
		}

		/* https://wiki.php.net/phpng-int - This is a declared property of an object, or an element of $GLOBALS */
		if (Z_TYPE_P(d) == IS_INDIRECT) {
			d = Z_INDIRECT_P(d);
		}
		if (Z_TYPE_P(d) == IS_UNDEF) {
			/* This is an undefined declared typed property of an object. */
			/* This can't be a value or a reference in an array - except maybe for $GLOBALS, which has other issues. */
			ZEND_ASSERT(!serialize_props);
			FAIL_IF_NON_ZERO(igbinary_serialize_null(igsd));
			continue;
		}

		if (key == NULL) {
			/* Key is numeric */
			FAIL_IF_NON_ZERO(igbinary_serialize_long(igsd, key_index));
		} else {
			/* Key is string */
			FAIL_IF_NON_ZERO(igbinary_serialize_string(igsd, key));
		}

		/* we should still add element even if it's not OK,
		 * since we already wrote the length of the array before */
		FAIL_IF_NON_ZERO(igbinary_serialize_scalar_or_zval(igsd, d));
	} ZEND_HASH_FOREACH_END();
	if (object) {
		zend_release_properties(h);
	} else if (h_held != NULL && GC_DELREF(h_held) == 0) {
		zend_array_destroy(h_held);
	}

	return 0;
fail:
	if (object) {
		zend_release_properties(h);
	} else if (h_held != NULL && GC_DELREF(h_held) == 0) {
		zend_array_destroy(h_held);
	}

	return 1;
}
/* }}} */
/* {{{ igbinary_serialize_array_ref */
/** Serializes array reference (or reference in an object). Returns 0 on success. */
/* TODO: Use different result codes for missing keys and errors */
zend_always_inline static int igbinary_serialize_array_ref(struct igbinary_serialize_data *igsd, zval * const z, bool object) {
	size_t t;
	uintptr_t key;  /* The address of the pointer to the zend_refcounted struct or other struct */
	static int INVALID_KEY;  /* Not used, but we take the pointer of this knowing other zvals won't share it*/

	/* Similar to php_var_serialize_intern's first part, as well as php_add_var_hash, for printing R: (reference) or r:(object) */
	/* However, it differs from the built in serialize() in that references to objects are preserved when serializing and unserializing? (TODO check, test for backwards compatibility) */

	ZEND_ASSERT(Z_ISREF_P(z) || (object && Z_TYPE_P(z) == IS_OBJECT) || Z_TYPE_P(z) == IS_ARRAY);
	// zend_bool is_ref = Z_ISREF_P(z);
	/* Do I have to dereference object references so that reference ids will be the same as in php5? */
	/* If I do, then more tests fail. */
	/* is_ref || IS_OBJECT implies it has a unique refcounted struct */
	// NOTE: The original code would always use the same memory address - Z_COUNTED_P is the start of an object/array/reference
// 	if (object && Z_TYPE_P(z) == IS_OBJECT) {
// 		key = (uintptr_t)Z_OBJ_P(z); /* expand object handle(uint32_t), cast to 32-bit/64-bit pointer */
// 	} else if (is_ref) {
// 		/* NOTE: PHP switched from `zval*` to `zval` for the values stored in HashTables.
// 		 * If an array has two references to the same ZVAL, then those references will have different zvals.
// 		 * We use Z_COUNTED_P(ref), which will be the same if (and only if) the references are the same. */
// 		/* is_ref implies there is a unique reference counting pointer for the reference */
// 		key = (uintptr_t)Z_COUNTED_P(z);
// 	} else if (EXPECTED(Z_TYPE_P(z) == IS_ARRAY)) {
// 		key = (uintptr_t)Z_ARR_P(z);
// 	} else {
// 		/* Nothing else is going to reference this when this is serialized, this isn't ref counted or an object, shouldn't be reached. */
// 		/* Increment the reference id for the deserializer, give up. */
// 		++igsd->references_id;
// 		php_error_docref(NULL, E_NOTICE, "igbinary_serialize_array_ref expected either object or reference (param object=%s), got neither (zend_type=%d)", object ? "true" : "false", (int)Z_TYPE_P(z));
// 		return 1;
// 	}

	/* FIXME hack? If the top-level element was an array, we assume that it can't be a reference when we serialize it, */
	/* because that's the way it was serialized in php5. */
	/* Does this work with different forms of recursive arrays? */
	if (igsd->references_id == 0 && !object) {
		key = (uintptr_t)&INVALID_KEY;
	} else {
		key = (uintptr_t)z->value.ptr;
	}

	t = hash_si_ptr_find_or_insert(&igsd->references, key, igsd->references_id);
	if (t == SIZE_MAX) {
		/* This is a brand new object/array/reference entry with a key equal to igsd->references_id */
		igsd->references_id++;
		if (UNEXPECTED(igsd->references_id >= IGBINARY_REFERENCE_TO_NULL)) {
			zend_error(E_WARNING, "igbinary_serialize: Saw too many references");
			return 1;
		}
		/* We only need to call this if the array/object is new, in case __serialize or other methods return temporary arrays or modify arrays that were serialized earlier */
		igsd_addref_and_defer_dtor(&igsd->deferred_dtor_tracker, z);
		return 2;
	}

	if (UNEXPECTED(t == IGBINARY_REFERENCE_TO_NULL)) {
		/* This object was serialized as null the first time it was seen */
		return igbinary_serialize_null(igsd);
	}

	/* TODO: Properly handle running out of memory in this helper function. */
	/* It returns 1 both for running out of memory and inserting a new entry. */
	enum igbinary_type type;
	if (t <= 0xff) {
		type = object ? igbinary_type_objref8 : igbinary_type_ref8;
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, (uint8_t)type, (uint8_t)t));
	} else if (t <= 0xffff) {
		type = object ? igbinary_type_objref16 : igbinary_type_ref16;
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, (uint8_t)type, (uint16_t)t))
	} else {
		type = object ? igbinary_type_objref32 : igbinary_type_ref32;
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, (uint8_t)type, (uint32_t)t))
	}
	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_try_add_sleep_prop */
/** Adds the property named name to ht if it exists. Mirrors php_var_serialize_try_add_sleep_prop() in ext/standard/var.c. */
static int igbinary_serialize_try_add_sleep_prop(HashTable *ht, HashTable *props, zend_string *name, zend_string *error_name, zval *z) {
	zval *val = zend_hash_find(props, name);
	if (val == NULL) {
		return FAILURE;
	}

	if (Z_TYPE_P(val) == IS_INDIRECT) {
		val = Z_INDIRECT_P(val);
		if (Z_TYPE_P(val) == IS_UNDEF) {
#if PHP_VERSION_ID >= 70400
			/* Uninitialized typed properties are skipped silently */
			if (zend_get_typed_property_info_for_slot(Z_OBJ_P(z), val) != NULL) {
				return SUCCESS;
			}
#endif
			return FAILURE;
		}
	}

	if (Z_ISREF_P(val) && Z_REFCOUNT_P(val) == 1) {
		/* Don't let the reference added below turn this into a PHP reference in the serialized data */
		val = Z_REFVAL_P(val);
	}

	if (!zend_hash_add(ht, name, val)) {
		php_error_docref(NULL, IGBINARY_SLEEP_E_LEVEL, "\"%s\" is returned from __sleep() multiple times", ZSTR_VAL(error_name));
		return SUCCESS;
	}

	Z_TRY_ADDREF_P(val);
	return SUCCESS;
}
/* }}} */
/* {{{ igbinary_serialize_try_add_mangled_sleep_prop */
static int igbinary_serialize_try_add_mangled_sleep_prop(HashTable *ht, HashTable *props, const char *scope, size_t scope_len, zend_string *name, zval *z, zend_class_entry *ce) {
	zend_string *mangled_name = zend_mangle_property_name(scope, scope_len, ZSTR_VAL(name), ZSTR_LEN(name), ce->type == ZEND_INTERNAL_CLASS);
	int r = igbinary_serialize_try_add_sleep_prop(ht, props, mangled_name, name, z);
	zend_string_release(mangled_name);
	return r;
}
/* }}} */
/* {{{ igbinary_serialize_get_sleep_props */
/** Collects the properties named by the return value of __sleep() into ht. Mirrors php_var_serialize_get_sleep_props() in ext/standard/var.c. */
static int igbinary_serialize_get_sleep_props(HashTable *ht, zval *z, zend_class_entry *ce, HashTable *sleep_retval) {
	HashTable *props = zend_get_properties_for(z, ZEND_PROP_PURPOSE_SERIALIZE);
	zval *name_val;
	int retval = SUCCESS;

	ZEND_HASH_FOREACH_VAL_IND(sleep_retval, name_val) {
		zend_string *name;

		ZVAL_DEREF(name_val);
		if (Z_TYPE_P(name_val) != IS_STRING) {
			php_error_docref(NULL, IGBINARY_SLEEP_E_LEVEL,
					"%s::__sleep() should return an array only containing the names of instance-variables to serialize",
					ZSTR_VAL(ce->name));
		}

		name = zval_get_string(name_val);
		if (props == NULL || (
			igbinary_serialize_try_add_sleep_prop(ht, props, name, name, z) == FAILURE &&
			igbinary_serialize_try_add_mangled_sleep_prop(ht, props, ZSTR_VAL(ce->name), ZSTR_LEN(ce->name), name, z, ce) == FAILURE &&
			igbinary_serialize_try_add_mangled_sleep_prop(ht, props, "*", 1, name, z, ce) == FAILURE
		)) {
			php_error_docref(NULL, IGBINARY_SLEEP_E_LEVEL,
				"\"%s\" returned as member variable from __sleep() but does not exist", ZSTR_VAL(name));
#if PHP_VERSION_ID < 80000
			zend_hash_add(ht, name, &EG(uninitialized_zval));
#endif
		}
		zend_string_release(name);

		if (UNEXPECTED(EG(exception))) {
			retval = FAILURE;
			break;
		}
	} ZEND_HASH_FOREACH_END();

	zend_release_properties(props);
	return retval;
}
/* }}} */
/* {{{ igbinary_serialize_object_name */
/**
 * Serialize a PHP object's class name.
 * Note that this deliberately ignores the compact_strings setting.
 */
inline static int igbinary_serialize_object_name(struct igbinary_serialize_data *igsd, zend_string *class_name) {
	struct hash_si_result result = hash_si_find_or_insert(&igsd->strings, class_name, igsd->string_count);
	if (result.code == hash_si_code_inserted) {
		const size_t name_len = ZSTR_LEN(class_name);
		igsd->string_count += 1;
		if (UNEXPECTED(igsd->string_count == 0)) {
			zend_error(E_WARNING, "igbinary_serialize: Saw too many strings");
			return 1;
		}

		if (name_len <= 0xff) {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, igbinary_type_object8, (uint8_t)name_len))
		} else if (EXPECTED(name_len <= 0xffff)) {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, igbinary_type_object16, (uint16_t)name_len))
		} else {
#if SIZEOF_SIZE_T > 4
			if (UNEXPECTED(name_len > 0xffffffff)) {
				zend_error(E_WARNING, "igbinary_serialize_object_name: class name does not fit in 32 bits");
				return 1;
			}
#endif

			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, igbinary_type_object32, (uint32_t)name_len))
		}

		RETURN_1_IF_NON_ZERO(igbinary_serialize_resize(igsd, name_len));

		memcpy(igsd->buffer + igsd->buffer_size, ZSTR_VAL(class_name), name_len);
		igsd->buffer_size += name_len;
	} else if (EXPECTED(result.code == hash_si_code_exists)) {
		/* already serialized string */
		uint32_t value = result.value;
		if (value <= 0xff) {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, (uint8_t)igbinary_type_object_id8, (uint8_t)value))
		} else if (value <= 0xffff) {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, (uint8_t)igbinary_type_object_id16, (uint16_t)value))
		} else {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, (uint8_t)igbinary_type_object_id32, (uint32_t)value))
		}
	} else {
		return 1; /* Failed to allocate copy of string */
	}

	return 0;
}
/* }}} */
/* {{{ igbinary_serialize_object_as_null */
/**
 * Serializes as null an object that igbinary_serialize_array_ref() just registered as a new reference target.
 * igbinary_unserialize() does not count nulls as reference targets: unregister the object so that later reference ids
 * stay in sync, and serialize later references to it as null too, like serialize() does.
 */
static ZEND_COLD int igbinary_serialize_object_as_null(struct igbinary_serialize_data *igsd, zval *z) {
	igsd->references_id--;
	hash_si_ptr_set(&igsd->references, (uintptr_t)Z_OBJ_P(z), IGBINARY_REFERENCE_TO_NULL);
	igsd->has_objects_as_null = true;
	RETURN_1_IF_NON_ZERO(igbinary_serialize_null(igsd));
	return IGBINARY_SERIALIZED_AS_NULL;
}
/* }}} */
/* igbinary_serialize_object_old_serializer_class {{{ */
static ZEND_COLD int igbinary_serialize_object_old_serializer_class(struct igbinary_serialize_data* igsd, zval *z, zend_class_entry *ce) {
	unsigned char *serialized_data = NULL;
	size_t serialized_len;
	int r = 0;

	if (ce->serialize(z, &serialized_data, &serialized_len, (zend_serialize_data *)NULL) == SUCCESS && !EG(exception)) {
		if (UNEXPECTED(igbinary_serialize_object_name(igsd, ce->name) != 0)) {
			goto failure;
		}

		if (serialized_len <= 0xff) {
			if (UNEXPECTED(igbinary_serialize8_and_8(igsd, igbinary_type_object_ser8, (uint8_t)serialized_len) != 0)) {
				goto failure;
			}
		} else if (serialized_len <= 0xffff) {
			if (UNEXPECTED(igbinary_serialize8_and_16(igsd, (uint8_t)igbinary_type_object_ser16, (uint16_t)serialized_len) != 0)) {
				goto failure;
			}
		} else {
#if SIZEOF_ZEND_LONG > 4
			if (UNEXPECTED(serialized_len > 0xffffffff)) {
				zend_error(E_WARNING, "igbinary_serialize_object_old_serializer_class: serialize() data 4GB or larger is not supported");
				goto failure;
			}
#endif
			if (UNEXPECTED(igbinary_serialize8_and_32(igsd, (uint8_t)igbinary_type_object_ser32, (uint32_t)serialized_len) != 0)) {
				goto failure;
			}
		}

		if (UNEXPECTED(igbinary_serialize_resize(igsd, serialized_len))) {
			goto failure;
		}

		memcpy(igsd->buffer + igsd->buffer_size, serialized_data, serialized_len);
		igsd->buffer_size += serialized_len;
	} else if (EG(exception)) {
		/* exception, return failure */
failure:
		r = 1;
	} else {
		/* Serialization callback failed, assume null output */
		r = igbinary_serialize_object_as_null(igsd, z);
	}

	if (serialized_data) {
		efree(serialized_data);
	}

	return r;
}
/* }}} */
/* igbinary_var_serialize_call_magic_serialize {{{ */
// Source: ext/standard/var.c from php-src
#if PHP_VERSION_ID >= 70400
inline static int igbinary_var_serialize_call_magic_serialize(zval *retval, zval *obj)
{
#if PHP_VERSION_ID >= 80000
	BG(serialize_lock)++;
	zend_call_known_instance_method_with_0_params(
		Z_OBJCE_P(obj)->__serialize, Z_OBJ_P(obj), retval);
	BG(serialize_lock)--;

	if (EG(exception)) {
		zval_ptr_dtor(retval);
		return 1;
	}
#else
	zval fname;
	int res;

	ZVAL_STRINGL(&fname, "__serialize", sizeof("__serialize") - 1);
	// XXX does this work with the standard serializer?
	BG(serialize_lock)++;
	res = call_user_function(CG(function_table), obj, &fname, retval, 0, 0);
	BG(serialize_lock)--;
	zval_ptr_dtor_str(&fname);

	if (res == FAILURE || Z_ISUNDEF_P(retval)) {
		zval_ptr_dtor(retval);
		return 1;
	}
#endif

	if (Z_TYPE_P(retval) != IS_ARRAY) {
		zval_ptr_dtor(retval);
		zend_type_error("%s::__serialize() must return an array", ZSTR_VAL(Z_OBJCE_P(obj)->name));
		return 1;
	}

	return 0;
}
#endif
/* }}} */
/* igbinary_serialize_object_new_serializer {{{ */
#if PHP_VERSION_ID >= 70400
inline static int igbinary_serialize_object_new_serializer(struct igbinary_serialize_data* igsd, zval *z, zend_class_entry *ce) {
	zval retval;
	int r = 0;

	// Call retval = __serialize(z), which returns an array or fails.
	if (igbinary_var_serialize_call_magic_serialize(&retval, z)) {
		// retval is already freed
		if (!EG(exception)) {
			return igbinary_serialize_object_as_null(igsd, z);
		}
		return 1;
	}
	// fprintf(stderr, "Serialize returned a value of type %d\n", Z_TYPE(retval));
	if (UNEXPECTED(igbinary_serialize_object_name(igsd, ce->name) != 0)) {
		zval_ptr_dtor(&retval);
		return 1;
	}
	// This serializes an object name followed by an array, in the same format used when no serializers exist.
	// object is false because this is the array returned by __serialize() for the object.
	// TODO: Add tests that this works properly when the same array is reused.
	r = igbinary_serialize_array(igsd, &retval, false, false, false);
	zval_ptr_dtor(&retval);
	if (UNEXPECTED(r)) {
		return 1;
	}
	return EG(exception) != NULL;
}
#endif
/* }}} */
/* {{{ igbinary_serialize_object_enum_case */
#if PHP_VERSION_ID >= 80100
inline static int igbinary_serialize_object_enum_case(struct igbinary_serialize_data *igsd, zend_object *obj, zend_class_entry *ce) {
	if (UNEXPECTED(igbinary_serialize_object_name(igsd, ce->name) != 0)) {
		return 1;
	}
	if (UNEXPECTED(igbinary_serialize8(igsd, (uint8_t)igbinary_type_enum_case))) {
		return 1;
	}
	zval *case_name = zend_enum_fetch_case_name(obj);
	ZEND_ASSERT(Z_TYPE_P(case_name) == IS_STRING);
	return igbinary_serialize_string(igsd, Z_STR_P(case_name));
}
#endif
/* }}} */
#if PHP_VERSION_ID >= 80100
/* {{{ igbinary_serialize_object_declared_properties */
/**
 * Serializes the declared properties of an object that has no properties table, without building one.
 * Mirrors the optimization in php_var_serialize_intern(): the table would otherwise stay allocated for the lifetime of the object.
 */
static int igbinary_serialize_object_declared_properties(struct igbinary_serialize_data *igsd, zend_object *obj) {
	zend_class_entry *ce = obj->ce;
	uint32_t count = 0;
	uint32_t remaining;
	int i;

	for (i = 0; i < ce->default_properties_count; i++) {
		zend_property_info *prop_info = ce->properties_info_table[i];
		if (prop_info != NULL && Z_TYPE_P(OBJ_PROP(obj, prop_info->offset)) != IS_UNDEF) {
			count++;
		}
	}

	if (count <= 0xff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_8(igsd, igbinary_type_array8, (uint8_t)count));
	} else if (count <= 0xffff) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_16(igsd, igbinary_type_array16, (uint16_t)count));
	} else {
		RETURN_1_IF_NON_ZERO(igbinary_serialize8_and_32(igsd, igbinary_type_array32, count));
	}

	remaining = count;
	for (i = 0; remaining > 0 && i < ce->default_properties_count; i++) {
		zend_property_info *prop_info = ce->properties_info_table[i];
		zval *prop;

		if (prop_info == NULL) {
			continue;
		}
		prop = OBJ_PROP(obj, prop_info->offset);
		if (Z_TYPE_P(prop) == IS_UNDEF) {
			continue;
		}
		RETURN_1_IF_NON_ZERO(igbinary_serialize_string(igsd, prop_info->name));
		RETURN_1_IF_NON_ZERO(igbinary_serialize_scalar_or_zval(igsd, prop));
		remaining--;
	}

	/* A hook may have unset properties of this object while its other properties were being serialized. */
	/* Pad with nulls, which igbinary_unserialize() skips, to match the count written above. */
	for (; remaining > 0; remaining--) {
		RETURN_1_IF_NON_ZERO(igbinary_serialize_null(igsd));
	}

	return 0;
}
/* }}} */
#endif
/* {{{ igbinary_serialize_object_sleep */
/** Serializes the class name and the properties named by __sleep(). Mirrors php_var_serialize_class() in ext/standard/var.c. */
static int igbinary_serialize_object_sleep(struct igbinary_serialize_data *igsd, zval *z, zend_class_entry *ce, zend_function *sleep_fn) {
	zval retval;
	zval props;
	HashTable *sleep_retval;
	int r;

	BG(serialize_lock)++;
#if PHP_VERSION_ID >= 80000
	zend_call_known_instance_method(sleep_fn, Z_OBJ_P(z), &retval, 0, NULL);
#else
	{
		zval fname;
		(void)sleep_fn;
		ZVAL_STRINGL(&fname, "__sleep", sizeof("__sleep") - 1);
		if (call_user_function(CG(function_table), z, &fname, &retval, 0, 0) == FAILURE) {
			ZVAL_UNDEF(&retval);
		}
		zval_ptr_dtor_str(&fname);
	}
#endif
	BG(serialize_lock)--;

	if (UNEXPECTED(EG(exception))) {
		zval_ptr_dtor(&retval);
		return 1;
	}
	if (UNEXPECTED(Z_ISUNDEF(retval))) {
		return igbinary_serialize_object_as_null(igsd, z);
	}

#if PHP_VERSION_ID >= 80100
	sleep_retval = Z_TYPE(retval) == IS_ARRAY ? Z_ARRVAL(retval) : NULL;
#else
	/* Objects were accepted before php 8.1 */
	sleep_retval = HASH_OF(&retval);
#endif
	if (UNEXPECTED(sleep_retval == NULL)) {
		zval_ptr_dtor(&retval);
		php_error_docref(NULL, IGBINARY_SLEEP_E_LEVEL, "%s::__sleep() should return an array only containing the names of instance-variables to serialize", ZSTR_VAL(ce->name));
		if (EG(exception)) {
			return 1;
		}
		return igbinary_serialize_object_as_null(igsd, z);
	}

	array_init_size(&props, zend_hash_num_elements(sleep_retval));
	r = igbinary_serialize_get_sleep_props(Z_ARRVAL(props), z, ce, sleep_retval);
	zval_ptr_dtor(&retval);

	if (r == SUCCESS) {
		r = igbinary_serialize_object_name(igsd, ce->name);
		if (r == 0) {
			r = igbinary_serialize_array(igsd, &props, false, false, false);
		}
	} else {
		r = 1;
	}
	zval_ptr_dtor(&props);

	return r;
}
/* }}} */
/* {{{ igbinary_serialize_object */
/** Serialize object.
 * @see ext/standard/var.c
 * */
inline static int igbinary_serialize_object(struct igbinary_serialize_data *igsd, zval *z) {
	PHP_CLASS_ATTRIBUTES;

	zend_class_entry *ce;

	int r;

	int ref_ser = igbinary_serialize_array_ref(igsd, z, true);
	if (ref_ser != 2) {
		return ref_ser;
	}

	ce = Z_OBJCE_P(z);

	if (IGBINARY_IS_NOT_SERIALIZABLE(ce)) {
		zend_throw_exception_ex(NULL, 0, "Serialization of '%s' is not allowed", ZSTR_VAL(ce->name));
		return 1;
	}

#if PHP_VERSION_ID >= 80100
	if (ce->ce_flags & ZEND_ACC_ENUM) {
		return igbinary_serialize_object_enum_case(igsd, Z_OBJ_P(z), ce);
	}
#endif

#if PHP_VERSION_ID >= 70400
#if PHP_VERSION_ID >= 80000
	if (ce->__serialize)
#else
	if (zend_hash_str_exists(&ce->function_table, "__serialize", sizeof("__serialize")-1))
#endif
	{
		// fprintf(stderr, "Going to serialize %s\n", ZSTR_VAL(ce->name));
		return igbinary_serialize_object_new_serializer(igsd, z, ce);
	}
#endif
	if (ce->serialize != NULL) {
		return igbinary_serialize_object_old_serializer_class(igsd, z, ce);
	}

	if (ce != PHP_IC_ENTRY) {
		zend_function *sleep_fn = zend_hash_str_find_ptr(&ce->function_table, "__sleep", sizeof("__sleep") - 1);
		if (sleep_fn != NULL) {
			return igbinary_serialize_object_sleep(igsd, z, ce, sleep_fn);
		}
	}

	/* serialize class name */
	PHP_SET_CLASS_ATTRIBUTES(z);
	r = igbinary_serialize_object_name(igsd, class_name);
	PHP_CLEANUP_CLASS_ATTRIBUTES();
	if (UNEXPECTED(r != 0)) {
		return 1;
	}

#if PHP_VERSION_ID >= 80100
	if (Z_OBJ_P(z)->properties == NULL
	 && Z_OBJ_HT_P(z)->get_properties_for == NULL
	 && Z_OBJ_HT_P(z)->get_properties == zend_std_get_properties
#if PHP_VERSION_ID >= 80400
	 && !zend_object_is_lazy(Z_OBJ_P(z))
#endif
	) {
		return igbinary_serialize_object_declared_properties(igsd, Z_OBJ_P(z));
	}
#endif

	return igbinary_serialize_array(igsd, z, true, incomplete_class, false);
}
/* }}} */
/* {{{ igbinary_warn_serialize_resource */
static ZEND_COLD int igbinary_warn_serialize_resource(zval *z) {
	const char *resource_type;
	resource_type = zend_rsrc_list_get_rsrc_type(Z_RES_P(z));
	if (!resource_type) {
		resource_type = "Unknown";
	}
	php_error_docref(NULL, E_DEPRECATED, "Cannot serialize resource(%s) and resources may be converted to objects that cannot be serialized in future php releases. Serializing the value as null instead", resource_type);
	return EG(exception) != NULL;
}
/* }}} */
/* {{{ igbinary_serialize_check_stack_limit */
/** Mirrors php_serialize_check_stack_limit() in ext/standard/var.c: turns deep
 *  recursion into a catchable Error instead of a C stack-overflow crash. No-op
 *  on builds without the Zend stack-limit feature (PHP < 8.3). The error is
 *  thrown directly (as PHP 8.3 core does) since zend_call_stack_size_error()
 *  has no public declaration before 8.4. */
static zend_always_inline bool igbinary_serialize_check_stack_limit(void) {
#ifdef ZEND_CHECK_STACK_LIMIT
	if (UNEXPECTED(zend_call_stack_overflowed(EG(stack_limit)))) {
		zend_throw_error(NULL, "Maximum call stack size reached. Infinite recursion?");
		return true;
	}
#endif
	return false;
}
/* }}} */
/* {{{ igbinary_serialize_zval */
/** Serialize zval. */
static int igbinary_serialize_zval(struct igbinary_serialize_data *igsd, zval *z) {
	if (UNEXPECTED(igbinary_serialize_check_stack_limit())) {
		return 1;
	}
	if (Z_ISREF_P(z)) {
		if (Z_REFCOUNT_P(z) >= 2) {
			RETURN_1_IF_NON_ZERO(igbinary_serialize8(igsd, (uint8_t)igbinary_type_ref))

			switch (Z_TYPE_P(Z_REFVAL_P(z))) {
			case IS_ARRAY:
				return igbinary_serialize_array(igsd, z, false, false, true);
			case IS_OBJECT:
				if (EXPECTED(!igsd->has_objects_as_null) || hash_si_ptr_find(&igsd->references, (uintptr_t)Z_OBJ_P(Z_REFVAL_P(z))) != IGBINARY_REFERENCE_TO_NULL) {
					int r = igbinary_serialize_object(igsd, Z_REFVAL_P(z));
					if (EXPECTED(r != IGBINARY_SERIALIZED_AS_NULL)) {
						return r;
					}
					/* igbinary_unserialize() will create a reference to null: register it like a reference to a scalar */
					r = igbinary_serialize_array_ref(igsd, z, false);
					ZEND_ASSERT(r != 0);
					return r == 2 ? 0 : 1;
				}
				/* The object was serialized as null before: serialize a reference to null */
				/* fallthrough */
			default:
				{
					/* Serialize a reference if zval already added */
					int ref_ser = igbinary_serialize_array_ref(igsd, z, false);
					if (ref_ser != 2) {
						return ref_ser;
					}
					/* Fall through */
				}
			}
		}

		z = Z_REFVAL_P(z);
	}
	switch (Z_TYPE_P(z)) {
		case IS_RESOURCE:
			if (igbinary_warn_serialize_resource(z)) {
				return 1;
			}
			return igbinary_serialize_null(igsd);
		case IS_OBJECT:
			{
				int r = igbinary_serialize_object(igsd, z);
				return r == IGBINARY_SERIALIZED_AS_NULL ? 0 : r;
			}
		case IS_ARRAY:
			/* if is_ref, then php5 would have called igbinary_serialize_array_ref */
			return igbinary_serialize_array(igsd, z, false, false, true);
		case IS_STRING:
			return igbinary_serialize_string(igsd, Z_STR_P(z));
		case IS_LONG:
			return igbinary_serialize_long(igsd, Z_LVAL_P(z));
		case IS_UNDEF:
			// https://github.com/igbinary/igbinary/issues/134
			// TODO: In a new major version, could have a separate type for IS_UNDEF, which would unset the property in an object context?
			// fallthrough
		case IS_NULL:
			return igbinary_serialize_null(igsd);
		case IS_TRUE:
			return igbinary_serialize_bool(igsd, 1);
		case IS_FALSE:
			return igbinary_serialize_bool(igsd, 0);
		case IS_DOUBLE:
			return igbinary_serialize_double(igsd, Z_DVAL_P(z));
		default:
			zend_error(E_ERROR, "igbinary_serialize_zval: zval has unknown type %d", (int)Z_TYPE_P(z));
			return 1;
	}

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_data_init */
/** Inits igbinary_unserialize_data. */
inline static int igbinary_unserialize_data_init(struct igbinary_unserialize_data *igsd) {
	struct igbinary_value_ref *references;
	zend_string **strings;
	/* Initialize the recursion guard fields before any path that can fail, */
	/* so callers that ignore the return value still see defined values. */
	igsd->cur_depth = 0;
	igsd->max_depth = IGBINARY_G(unserialize_max_depth);
	references = emalloc(sizeof(igsd->references[0]) * 4);
	if (UNEXPECTED(references == NULL)) {
		return 1;
	}
	strings = (zend_string **)emalloc(sizeof(zend_string *) * 4);
	if (UNEXPECTED(strings == NULL)) {
		/* We failed to allocate memory for strings. Fail and free everything we allocated */
		efree(references);
		return 1;
	}
	igsd->buffer = NULL;
	igsd->buffer_end = NULL;
	igsd->buffer_ptr = NULL;

	igsd->strings = NULL;
	igsd->strings_count = 0;
	igsd->strings_capacity = 4;

	igsd->references = references;
	igsd->references_count = 0;
	igsd->references_capacity = 4;

	igsd->strings = strings;

	/** Don't bother allocating zvals which __wakeup or __unserialize, probably not common */
	igsd->deferred = NULL;
	igsd->deferred_count = 0;
	igsd->deferred_capacity = 0;
	igsd->deferred_finished = 0;

	igsd->deferred_dtor_tracker.zvals = NULL;
	igsd->deferred_dtor_tracker.count = 0;
	igsd->deferred_dtor_tracker.capacity = 0;
#if PHP_VERSION_ID >= 70400
	igsd->ref_props = NULL;
#endif
	igsd->allowed_classes = NULL;

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_data_deinit */
/** Deinits igbinary_unserialize_data. */
inline static void igbinary_unserialize_data_deinit(struct igbinary_unserialize_data *igsd) {
	if (igsd->strings) {
		size_t i;
		size_t strings_count = igsd->strings_count;
		zend_string **strings = igsd->strings;
		for (i = 0; i < strings_count; i++) {
			zend_string *s = strings[i];
#if ZEND_DEBUG
			ZEND_ASSERT(GC_REFCOUNT(s) >= 1);
#endif
			zend_string_release_ex(s, 0); /* Should only create interned or non-persistent strings when unserializing */
		}

		efree(strings);
	}

	if (igsd->references) {
		efree(igsd->references);
	}
	if (igsd->deferred) {
		struct deferred_call *calls = igsd->deferred;
		if (!igsd->deferred_finished) {
			/* Unserialization failed: don't call the destructor of objects whose __wakeup() or __unserialize() won't be called. */
			/* Each entry holds a reference to its object, which is released after marking the object as destructed. */
			uint32_t i;
			uint32_t n = igsd->deferred_count;
			for (i = 0; i < n; i++) {
				struct deferred_call *call = &calls[i];
#if PHP_VERSION_ID >= 70400
				if (call->is_unserialize) {
					struct deferred_unserialize_call *unserialize_call = &call->data.unserialize;
					GC_ADD_FLAGS(unserialize_call->object, IS_OBJ_DESTRUCTOR_CALLED);
					zval_ptr_dtor(&unserialize_call->param);
					OBJ_RELEASE(unserialize_call->object);
					continue;
				}
#endif
				GC_ADD_FLAGS(call->data.wakeup, IS_OBJ_DESTRUCTOR_CALLED);
				OBJ_RELEASE(call->data.wakeup);
			}
		}
		efree(calls);
	}
	free_deferred_dtors(&igsd->deferred_dtor_tracker);
#if PHP_VERSION_ID >= 70400
	if (igsd->ref_props) {
		zend_hash_destroy(igsd->ref_props);
		FREE_HASHTABLE(igsd->ref_props);
	}
#endif

	return;
}
/* }}} */
/* {{{ igbinary_unserialize_header_emit_warning */
/**
 * Warns about invalid byte headers
 * Precondition: igsd->buffer_size >= 4 */
static ZEND_COLD void igbinary_unserialize_header_emit_warning(struct igbinary_unserialize_data *igsd, int version) {
	int i;
	char buf[9], *it;
	for (i = 0; i < 4; i++) {
		if (!isprint((int)igsd->buffer[i])) {
			if (version != 0 && (((unsigned int)version) & 0xff000000) == (unsigned int)version) {
				// Check if high order byte was set instead of low order byte
				zend_error(E_WARNING, "igbinary_unserialize_header: unsupported version: %u, should be %u or %u (wrong endianness?)", (unsigned int)version, 0x00000001, (unsigned int)IGBINARY_FORMAT_VERSION);
				return;
			}
			// Binary data, or a version number from a future release.
			zend_error(E_WARNING, "igbinary_unserialize_header: unsupported version: %u, should be %u or %u", (unsigned int)version, 0x00000001, (unsigned int)IGBINARY_FORMAT_VERSION);
			return;
		}
	}

	/* To avoid confusion, if the first 4 bytes are all printable, print those instead of the integer representation to make debugging easier. */
	/* E.g. strings such as "a:2:" are emitted when an Array is serialized with serialize() instead of igbinary_serialize(), */
	/* and subsequently passed to igbinary_unserialize instead of unserialize(). */
	for (it = buf, i = 0; i < 4; i++) {
		char c = igsd->buffer[i];
		if (c == '"' || c == '\\') {
			*it++ = '\\';
		}
		*it++ = c;
	}
	*it = '\0';
	zend_error(E_WARNING, "igbinary_unserialize_header: unsupported version: \"%s\"..., should begin with a binary version header of \"\\x00\\x00\\x00\\x01\" or \"\\x00\\x00\\x00\\x%02x\"", buf, (int)IGBINARY_FORMAT_VERSION);
}
/* }}} */
/* {{{ igbinary_unserialize_header */
/** Unserialize header. Check for version. */
inline static int igbinary_unserialize_header(struct igbinary_unserialize_data *igsd) {
	uint32_t version;

	if (IGB_NEEDS_MORE_DATA(igsd, 5)) {
		zend_error(E_WARNING, "igbinary_unserialize_header: expected at least 5 bytes of data, got %u byte(s)", IGB_REMAINING_BYTES(igsd));
		return 1;
	}

	version = igbinary_unserialize32(igsd);

	/* Support older version 1 and the current format 2 */
	if (EXPECTED(version == IGBINARY_FORMAT_VERSION || version == 0x00000001)) {
		return 0;
	} else {
		igbinary_unserialize_header_emit_warning(igsd, version);
		return 1;
	}
}
/* }}} */
/* {{{ igbinary_unserialize8 */
/** Unserialize 8bit value. */
inline static uint8_t igbinary_unserialize8(struct igbinary_unserialize_data *igsd) {
	return *(igsd->buffer_ptr++);
}
/* }}} */
/* {{{ igbinary_unserialize16 */
/** Unserialize 16bit value. */
inline static uint16_t igbinary_unserialize16(struct igbinary_unserialize_data *igsd) {
	uint16_t ret =
	    ((uint16_t)(igsd->buffer_ptr[0]) << 8) |
	    ((uint16_t)(igsd->buffer_ptr[1]));
	igsd->buffer_ptr += 2;
	return ret;
}
/* }}} */
/* {{{ igbinary_unserialize32 */
/** Unserialize 32bit value. */
inline static uint32_t igbinary_unserialize32(struct igbinary_unserialize_data *igsd) {
	uint32_t ret =
	    ((uint32_t)(igsd->buffer_ptr[0]) << 24) |
	    ((uint32_t)(igsd->buffer_ptr[1]) << 16) |
	    ((uint32_t)(igsd->buffer_ptr[2]) << 8) |
	    ((uint32_t)(igsd->buffer_ptr[3]));
	igsd->buffer_ptr += 4;
	return ret;
}
/* }}} */
/* {{{ igbinary_unserialize64 */
/** Unserialize 64bit value. */
inline static uint64_t igbinary_unserialize64(struct igbinary_unserialize_data *igsd) {
	uint64_t ret =
	    ((uint64_t)((igsd->buffer_ptr[0])) << 56) |
	    ((uint64_t)((igsd->buffer_ptr[1])) << 48) |
	    ((uint64_t)((igsd->buffer_ptr[2])) << 40) |
	    ((uint64_t)((igsd->buffer_ptr[3])) << 32) |
	    ((uint64_t)((igsd->buffer_ptr[4])) << 24) |
	    ((uint64_t)((igsd->buffer_ptr[5])) << 16) |
	    ((uint64_t)((igsd->buffer_ptr[6])) << 8) |
	    ((uint64_t)((igsd->buffer_ptr[7])) << 0);
	igsd->buffer_ptr += 8;
	return ret;
}
/* }}} */
/* {{{ igbinary_unserialize_long */
/** Unserializes zend_long */
inline static int igbinary_unserialize_long(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zend_long *ret) {
	uint32_t tmp32;
#if SIZEOF_ZEND_LONG == 8
	uint64_t tmp64;
#endif

	if (t == igbinary_type_long8p || t == igbinary_type_long8n) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
			return 1;
		}

		*ret = (zend_long)(t == igbinary_type_long8n ? -1 : 1) * igbinary_unserialize8(igsd);
	} else if (t == igbinary_type_long16p || t == igbinary_type_long16n) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
			return 1;
		}

		*ret = (zend_long)(t == igbinary_type_long16n ? -1 : 1) * igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_long32p || t == igbinary_type_long32n) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
			return 1;
		}

		/* check for boundaries (perform only one comparison in common case) */
		tmp32 = igbinary_unserialize32(igsd);
#if SIZEOF_ZEND_LONG == 4
		if (UNEXPECTED(tmp32 >= 0x80000000 && (tmp32 > 0x80000000 || t == igbinary_type_long32p))) {
			zend_error(E_WARNING, "igbinary_unserialize_long: 64bit long on 32bit platform?");
			tmp32 = 0; /* t == igbinary_type_long32p ? LONG_MAX : LONG_MIN; */
		}
#endif
		*ret = (zend_long)(t == igbinary_type_long32n ? -1 : 1) * tmp32;
	} else {
		ZEND_ASSERT(t == igbinary_type_long64p || t == igbinary_type_long64n);
#if SIZEOF_ZEND_LONG == 8
		if (IGB_NEEDS_MORE_DATA(igsd, 8)) {
			zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
			return 1;
		}

		/* check for boundaries (perform only one comparison in common case) */
		tmp64 = igbinary_unserialize64(igsd);
		if (UNEXPECTED(tmp64 >= 0x8000000000000000 && (tmp64 > 0x8000000000000000 || t == igbinary_type_long64p))) {
			zend_error(E_WARNING, "igbinary_unserialize_long: too big 64bit long.");
			tmp64 = 0; /* t == igbinary_type_long64p ? LONG_MAX : LONG_MIN */
		}

		*ret = (zend_long)(t == igbinary_type_long64n ? -1 : 1) * tmp64;
#elif SIZEOF_ZEND_LONG == 4
		/* can't put 64bit long into 32bit one, placeholder zero */
		*ret = 0;
		igbinary_unserialize64(igsd);
		zend_error(E_WARNING, "igbinary_unserialize_long: 64bit long on 32bit platform");
#else
#error "Strange sizeof(zend_long)."
#endif
	}

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_double */
/** Unserializes double. */
inline static int igbinary_unserialize_double(struct igbinary_unserialize_data *igsd, double *ret) {
	union {
		double d;
		uint64_t u;
	} u;

	if (IGB_NEEDS_MORE_DATA(igsd, 8)) {
		zend_error(E_WARNING, "igbinary_unserialize_double: end-of-data");
		return 1;
	}

	u.u = igbinary_unserialize64(igsd);

	*ret = u.d;

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_string */
/** Unserializes string. Unserializes both actual string or by string id. Returns NULL on error. */
inline static zend_string *igbinary_unserialize_string(struct igbinary_unserialize_data *igsd, enum igbinary_type t) {
	size_t i;
	zend_string *zstr;
	if (t == igbinary_type_string_id8 || t == igbinary_type_object_id8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_string: end-of-data");
			return NULL;
		}
		i = igbinary_unserialize8(igsd);
	} else if (t == igbinary_type_string_id16 || t == igbinary_type_object_id16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_string: end-of-data");
			return NULL;
		}
		i = igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_string_id32 || t == igbinary_type_object_id32) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_string: end-of-data");
			return NULL;
		}
		i = igbinary_unserialize32(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_string: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return NULL;
	}

	if (i >= igsd->strings_count) {
		zend_error(E_WARNING, "igbinary_unserialize_string: string index is out-of-bounds");
		return NULL;
	}

	zstr = igsd->strings[i];
	// Add one more ref (currently not using any interned strings) - Callers of this will decrease refs as needed
#if PHP_VERSION_ID >= 80100
	zend_string_addref(zstr);
#else
	ZEND_ASSERT(!ZSTR_IS_INTERNED(zstr));
	GC_ADDREF(zstr);
#endif
	return zstr;
}
/* }}} */
/* igbinary_unserialize_extremely_long_chararray {{{ */
static ZEND_COLD zend_never_inline zend_string* igbinary_unserialize_extremely_long_chararray(struct igbinary_unserialize_data *igsd) {
#if SIZEOF_SIZE_T <= 4
	(void)igsd;
	zend_error(E_WARNING, "igbinary_unserialize_chararray: cannot unserialize 64-bit data on 32-bit platform");
	return NULL;
#else
	if (IGB_NEEDS_MORE_DATA(igsd, 8)) {
		zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
		return NULL;
	}
	size_t l = igbinary_unserialize64(igsd);
	if (IGB_NEEDS_MORE_DATA(igsd, l)) {
		zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
		return NULL;
	}

	if (igsd->strings_count + 1 > igsd->strings_capacity) {
		zend_string **new_strings;
		igsd->strings_capacity *= 2;

		new_strings = (zend_string **)erealloc(igsd->strings, sizeof(zend_string *) * igsd->strings_capacity);
		if (new_strings == NULL) {
			// The cleanup function will take care of destroying the allocated zend_strings.
			return NULL;
		}
		igsd->strings = new_strings;
	}

	zend_string *zstr = zend_string_init((const char*)igsd->buffer_ptr, l, 0);

	igsd->buffer_ptr += l;

	GC_ADDREF(zstr); /* definitely not interned. Add a reference in case the first reference gets deleted before reusing the temporary string */

	igsd->strings[igsd->strings_count] = zstr;
	igsd->strings_count += 1;
	return zstr;
#endif
}
/* }}} */
/* {{{ igbinary_unserialize_chararray */
/** Unserializes chararray of string. Returns NULL on error. */
inline static zend_string *igbinary_unserialize_chararray(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zend_bool check_interned) {
	size_t l;
	zend_string *zstr;

	if (t == igbinary_type_string8 || t == igbinary_type_object8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
			return NULL;
		}
		l = igbinary_unserialize8(igsd);
		/* Requires converting these into interned strings. Maybe add one-char in v3 of igbinary format?
		if (l == 1) {
			zstr = ZSTR_CHAR((zend_uchar)igsd->buffer[igsd->buffer_offset]);
			igsd->strings[igsd->strings_count] = zstr;
			igsd->strings_count += 1;
			igsd->buffer_offset++;
			return zstr;
		}
		*/
	} else if (t == igbinary_type_string16 || t == igbinary_type_object16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
			return NULL;
		}
		l = igbinary_unserialize16(igsd);
	} else if (EXPECTED(t == igbinary_type_string32 || t == igbinary_type_object32)) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
			return NULL;
		}
		l = igbinary_unserialize32(igsd);
	} else if (t == igbinary_type_string64) {
		return igbinary_unserialize_extremely_long_chararray(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_chararray: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return NULL;
	}
	if (IGB_NEEDS_MORE_DATA(igsd, l)) {
		zend_error(E_WARNING, "igbinary_unserialize_chararray: end-of-data");
		return NULL;
	}

	if (igsd->strings_count + 1 > igsd->strings_capacity) {
		zend_string **new_strings;
		igsd->strings_capacity *= 2;

		new_strings = (zend_string **)erealloc(igsd->strings, sizeof(zend_string *) * igsd->strings_capacity);
		if (new_strings == NULL) {
			// The cleanup function will take care of destroying the allocated zend_strings.
			return NULL;
		}
		igsd->strings = new_strings;
	}

#if PHP_VERSION_ID >= 80100
	if (check_interned && l < 100) {
		/*
		 * Reuse interned strings if possible for the following reasons:
		 * 1. Save memory (e.g. for strings in property default values of classes, for arrays repeating string field names, etc.)
		 * 2. Speed up checking if strings are identical.
		 * 3. Speed up the code that ends up using the return value of igbinary_unserialize().
		 *
		 * Note that this change has mixed results. unserialize-object-array and unserialize-stdclass have performance improve because all strings are already interned,
		 * but unserialize-stringarray on unstructured text has worse performance.
		 */
		zstr = zend_string_init_existing_interned((const char*)igsd->buffer_ptr, l, 0);
		zend_string_addref(zstr);
	} else
#endif
	{
		zstr = zend_string_init((const char*)igsd->buffer_ptr, l, 0);
		GC_ADDREF(zstr); /* definitely not interned. Add a reference in case the first reference gets deleted before reusing the temporary string */
	}

	igsd->buffer_ptr += l;

	igsd->strings[igsd->strings_count] = zstr;
	igsd->strings_count += 1;
	return zstr;
}
/* }}} */
/* {{{ igbinary_unserialize_zval_fast */
/** Unserializes common scalar values inline and falls back to igbinary_unserialize_zval() without consuming the type byte. */
static zend_always_inline int igbinary_unserialize_zval_fast(struct igbinary_unserialize_data *igsd, zval *const z, int flags) {
	enum igbinary_type t;

	if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
		return igbinary_unserialize_zval(igsd, z, flags);
	}

	t = (enum igbinary_type)igsd->buffer_ptr[0];
	switch (t) {
		case igbinary_type_null:
			igsd->buffer_ptr++;
			ZVAL_NULL(z);
			return 0;
		case igbinary_type_bool_false:
			igsd->buffer_ptr++;
			ZVAL_FALSE(z);
			return 0;
		case igbinary_type_bool_true:
			igsd->buffer_ptr++;
			ZVAL_TRUE(z);
			return 0;
		case igbinary_type_long8p:
			if (UNEXPECTED(IGB_NEEDS_MORE_DATA(igsd, 2))) {
				return igbinary_unserialize_zval(igsd, z, flags);
			}
			igsd->buffer_ptr++;
			ZVAL_LONG(z, igbinary_unserialize8(igsd));
			return 0;
		case igbinary_type_long16p:
			if (UNEXPECTED(IGB_NEEDS_MORE_DATA(igsd, 3))) {
				return igbinary_unserialize_zval(igsd, z, flags);
			}
			igsd->buffer_ptr++;
			ZVAL_LONG(z, igbinary_unserialize16(igsd));
			return 0;
		case igbinary_type_long8n:
		case igbinary_type_long16n:
		case igbinary_type_long32p:
		case igbinary_type_long32n:
		case igbinary_type_long64p:
		case igbinary_type_long64n:
		{
			zend_long tmp_long;
			igsd->buffer_ptr++;
			if (UNEXPECTED(igbinary_unserialize_long(igsd, t, &tmp_long))) {
				return 1;
			}
			ZVAL_LONG(z, tmp_long);
			return 0;
		}
		case igbinary_type_double:
		{
			double tmp_double;
			igsd->buffer_ptr++;
			if (UNEXPECTED(igbinary_unserialize_double(igsd, &tmp_double))) {
				return 1;
			}
			ZVAL_DOUBLE(z, tmp_double);
			return 0;
		}
		case igbinary_type_string_empty:
			igsd->buffer_ptr++;
			ZVAL_EMPTY_STRING(z);
			return 0;
		case igbinary_type_string_id8:
		case igbinary_type_string_id16:
		case igbinary_type_string_id32:
		{
			zend_string *tmp_str;
			igsd->buffer_ptr++;
			tmp_str = igbinary_unserialize_string(igsd, t);
			if (UNEXPECTED(tmp_str == NULL)) {
				return 1;
			}
			ZVAL_STR(z, tmp_str);
			return 0;
		}
		case igbinary_type_string8:
		case igbinary_type_string16:
		case igbinary_type_string32:
		case igbinary_type_string64:
		{
			zend_string *tmp_str;
			igsd->buffer_ptr++;
			tmp_str = igbinary_unserialize_chararray(igsd, t, 0);
			if (UNEXPECTED(tmp_str == NULL)) {
				return 1;
			}
			ZVAL_STR(z, tmp_str);
			return 0;
		}
		default:
			return igbinary_unserialize_zval(igsd, z, flags);
	}
}
/* }}} */
/* {{{ igbinary_unserialize_enter_nested */
/** Accounts for one more level of nested arrays or objects, like process_nested_array_data() and process_nested_object_data() in ext/standard/var_unserializer.re. */
static zend_always_inline int igbinary_unserialize_enter_nested(struct igbinary_unserialize_data *igsd) {
	if (UNEXPECTED(igsd->max_depth > 0 && igsd->cur_depth >= igsd->max_depth)) {
		php_error_docref(NULL, E_WARNING,
			"Maximum depth of " ZEND_LONG_FMT " exceeded. "
			"The depth limit can be changed using the max_depth igbinary_unserialize() option "
			"or the igbinary.unserialize_max_depth ini setting",
			igsd->max_depth);
		return 1;
	}
	igsd->cur_depth++;
	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_array */
/** Unserializes a PHP array. */
zend_always_inline static int igbinary_unserialize_array(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, int flags, zend_bool create_ref) {
	/* WANT_REF means that z will be wrapped by an IS_REFERENCE */
	uint32_t n;
	uint32_t i;

	enum igbinary_type key_type;

	HashTable *h;

	if (t == igbinary_type_array8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_array: end-of-data");
			return 1;
		}
		n = igbinary_unserialize8(igsd);
		if (n == 0) {
			if (create_ref) {
				/* NOTE: igbinary uses ZVAL_ARR() when reading the created reference, which assumes that the original array is refcounted. */
				/* This would have to be fixed to switch to ZVAL_EMPTY_ARRAY for the empty array (there's probably not benefit to making that switch). */
				/* Otherwise, using ZVAL_EMPTY_ARRAY would segfault. */
#if PHP_VERSION_ID >= 70300
				ZVAL_EMPTY_ARRAY(z);
#else
				array_init_size(z, 0);
#endif
				struct igbinary_value_ref ref;
				if (flags & WANT_REF) {
					ZVAL_NEW_REF(z, z);
					ref.reference.reference = Z_REF_P(z);
					ref.type = IG_REF_IS_REFERENCE;
				} else {
#if PHP_VERSION_ID >= 70300
					ref.type = IG_REF_IS_EMPTY_ARRAY;
#else
					ref.reference.array = Z_ARR_P(z);
					ref.type = IG_REF_IS_ARRAY;
#endif
				}
				/* add the new array to the list of unserialized references */
				RETURN_1_IF_NON_ZERO(igsd_append_ref(igsd, ref) == SIZE_MAX);
			} else {
				/* This only matters if __unserialize() would get called with an empty array */
#if PHP_VERSION_ID >= 70300
				ZVAL_EMPTY_ARRAY(z);
#else
				array_init_size(z, 0);
#endif
			}
			return 0;
		}
	} else if (t == igbinary_type_array16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_array: end-of-data");
			return 1;
		}
		n = igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_array32) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_array: end-of-data");
			return 1;
		}
		n = igbinary_unserialize32(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_array: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return 1;
	}

	/* n cannot be larger than the number of minimum "objects" in the array */
	if (IGB_NEEDS_MORE_DATA(igsd, n)) {
		zend_error(E_WARNING, "igbinary_unserialize_array: data size %zu smaller that requested array length %zu.", (size_t)IGB_REMAINING_BYTES(igsd), (size_t)n);
		return 1;
	}

	/* The depth is not restored on failure: igbinary_unserialize() gives up on the first error */
	if (create_ref) {
		RETURN_1_IF_NON_ZERO(igbinary_unserialize_enter_nested(igsd));
	}

	zval *z_deref = z;
	if (flags & WANT_REF) {
		if (!Z_ISREF_P(z)) {
			ZVAL_NEW_REF(z, z);
			z_deref = Z_REFVAL_P(z);
		}
	}
	array_init_size(z_deref, n);
	h = Z_ARRVAL_P(z_deref);
#if PHP_VERSION_ID >= 70200
	/* The array may contain references to itself, in which case we'll be modifying an
	 * rc>1 array. This is okay, since the array is, ostensibly, only visible to
	 * unserialize (in practice unserialization handlers also see it). */
	HT_ALLOW_COW_VIOLATION(h);
#endif
	if (create_ref) {
		/* Only create a reference if this is not from __unserialize(), because the existence of __unserialize can change */
		struct igbinary_value_ref ref;
		if (flags & WANT_REF) {
			// We converted to reference earlier.
			ref.reference.reference = Z_REF_P(z);
			ref.type = IG_REF_IS_REFERENCE;
		} else {
			ref.reference.array = Z_ARR_P(z_deref);
			ref.type = IG_REF_IS_ARRAY;
		}
		/* add the new array to the list of unserialized references */
		RETURN_1_IF_NON_ZERO(igsd_append_ref(igsd, ref) == SIZE_MAX);
	}

	for (i = 0; i < n; i++) {
		zval *vp;
		zend_long key_index = 0;
		zend_string *key_str = NULL; /* NULL means use key_index */

		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_array: end-of-data");
cleanup:
			/* Don't release the partially unserialized array here: it can contain objects with pending calls to __wakeup() or __unserialize(). */
			/* It is released by its owner after igbinary_unserialize_data_deinit() marked those objects as destructed. */
			return 1;
		}

		key_type = (enum igbinary_type)igbinary_unserialize8(igsd);

		switch (key_type) {
			case igbinary_type_long8p:
				/* Manually inline igbinary_unserialize_long() for array keys from 0 to 255, because they're the most common among integers. */
				if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
					zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
					goto cleanup;
				}

				key_index = igbinary_unserialize8(igsd);
				break;
			case igbinary_type_long16p:
				/* and for array keys from 0 to 65535. */
				if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
					zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
					goto cleanup;
				}

				key_index = igbinary_unserialize16(igsd);
				break;
			case igbinary_type_long8n:
			case igbinary_type_long16n:
			case igbinary_type_long32p:
			case igbinary_type_long32n:
			case igbinary_type_long64p:
			case igbinary_type_long64n:
				if (UNEXPECTED(igbinary_unserialize_long(igsd, key_type, &key_index))) {
					goto cleanup;
				}
				break;
			case igbinary_type_string_id8:
			case igbinary_type_string_id16:
			case igbinary_type_string_id32:
				key_str = igbinary_unserialize_string(igsd, key_type);
				if (UNEXPECTED(key_str == NULL)) {
					goto cleanup;
				}
				break;
			case igbinary_type_string8:
			case igbinary_type_string16:
			case igbinary_type_string32:
			case igbinary_type_string64:
				key_str = igbinary_unserialize_chararray(igsd, key_type, 1);
				if (UNEXPECTED(key_str == NULL)) {
					goto cleanup;
				}
				break;
			case igbinary_type_string_empty:
				key_str = ZSTR_EMPTY_ALLOC();
				break;
			case igbinary_type_null:
				continue;
			default:
				zend_error(E_WARNING, "igbinary_unserialize_array: unknown key type '%02x', position %zu", key_type, (size_t)IGB_BUFFER_OFFSET(igsd));
				goto cleanup;
		}

		/* first add key into array so references can properly and not stack allocated zvals */
		/* Use NULL because inserting UNDEF into array does not add a new element */
		if (key_str != NULL) {
			vp = igbinary_zend_hash_add_or_find(h, key_str);
			zend_string_release(key_str);
		} else {
			vp = igbinary_zend_hash_index_add_or_find(h, key_index);
		}

		ZEND_ASSERT(vp != NULL);
		if (Z_TYPE_P(vp) == IS_INDIRECT) {
			/* TODO: In php 8.1+, IS_INDIRECT checks and macros may become unnecessary
			 * due to $GLOBALS being converted to a regular array in https://wiki.php.net/rfc/restrict_globals_usage */
			vp = Z_INDIRECT_P(vp);
		}

		/* If there was an old value instead of an inserted IS_NULL zval (unlikely) and that old value was refcounted, then add a reference and defer freeing that reference */
		if (UNEXPECTED(Z_REFCOUNTED_P(vp))) {
			if (UNEXPECTED(igsd_defer_dtor(&igsd->deferred_dtor_tracker, vp))) {
				return 1;
			}

			ZVAL_NULL(vp);
		}

		ZEND_ASSERT(vp != NULL);
		if (UNEXPECTED(igbinary_unserialize_zval_fast(igsd, vp, WANT_CLEAR))) {
			return 1;
		}
	}

	if (create_ref) {
		igsd->cur_depth--;
	}

	return 0;
}
/* }}} */
#if PHP_VERSION_ID >= 70400
/* {{{ igbinary_unserialize_restore_prop_default */
/** Restores the default value of a typed property after failing to unserialize its value. Mirrors var_restore_prop_default() in ext/standard/var_unserializer.re. */
static void igbinary_unserialize_restore_prop_default(struct igbinary_unserialize_data *igsd, zend_object *obj, zend_property_info *info, zval *data) {
	zval *default_value = &obj->ce->default_properties_table[OBJ_PROP_TO_NUM(info->offset)];
	/* Release the value after the calls to __wakeup() or __unserialize(), like other values replaced during unserialization */
	igsd_defer_dtor(&igsd->deferred_dtor_tracker, data);
	ZVAL_COPY_OR_DUP_PROP(data, default_value);
}
/* }}} */
#endif
/* {{{ igbinary_unserialize_object_properties */
/** Unserializes the array of object properties and adds those to the object z. */
inline static int igbinary_unserialize_object_properties(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, const zend_class_entry *ce) {
	/* WANT_REF means that z will be wrapped by an IS_REFERENCE */
	uint32_t n;

	zval v;
	zval *z_deref;

	HashTable *h;
	zend_bool did_extend;

	if (t == igbinary_type_array8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_properties: end-of-data");
			return 1;
		}
		n = igbinary_unserialize8(igsd);
	} else if (t == igbinary_type_array16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_properties: end-of-data");
			return 1;
		}
		n = igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_array32) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_properties: end-of-data");
			return 1;
		}
		n = igbinary_unserialize32(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_object_properties: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return 1;
	}

	/* n cannot be larger than the number of minimum "objects" in the array */
	if (IGB_NEEDS_MORE_DATA(igsd, n)) {
		zend_error(E_WARNING, "%s: data size %zu smaller that requested array length %zu.", "igbinary_unserialize_object_properties", (size_t)IGB_REMAINING_BYTES(igsd), (size_t)n);
		return 1;
	}

	z_deref = z;
	ZVAL_DEREF(z_deref);

	/* empty array */
	if (n == 0) {
		return 0;
	}

	h = HASH_OF_OBJECT(z_deref);

	did_extend = 0;

	do {
		n--;
		zval *vp;
		enum igbinary_type key_type;
		zend_string *key_str = NULL; /* NULL means use key_index */

		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_properties: end-of-data");
			return 1;
		}

		key_type = (enum igbinary_type)igbinary_unserialize8(igsd);

		switch (key_type) {
			case igbinary_type_long8p:
			case igbinary_type_long8n:
			case igbinary_type_long16p:
			case igbinary_type_long16n:
			case igbinary_type_long32p:
			case igbinary_type_long32n:
			case igbinary_type_long64p:
			case igbinary_type_long64n:
			{
				zend_long key_index = 0;
				if (UNEXPECTED(igbinary_unserialize_long(igsd, key_type, &key_index))) {
					return 1;
				}
				key_str = zend_long_to_str(key_index);
				if (UNEXPECTED(key_str == NULL)) {
					return 1;
				}
				break;
			}
			case igbinary_type_string_id8:
			case igbinary_type_string_id16:
			case igbinary_type_string_id32:
				key_str = igbinary_unserialize_string(igsd, key_type);
				if (UNEXPECTED(key_str == NULL)) {
					return 1;
				}
				break;
			case igbinary_type_string8:
			case igbinary_type_string16:
			case igbinary_type_string32:
			case igbinary_type_string64:
				key_str = igbinary_unserialize_chararray(igsd, key_type, 1);
				if (UNEXPECTED(key_str == NULL)) {
					return 1;
				}
				break;
			case igbinary_type_string_empty:
				key_str = ZSTR_EMPTY_ALLOC();
				break;
			case igbinary_type_null:
				continue;  /* Skip unserializing this element, serialized with no value. In C, this applies to loop, not switch. */
			default:
				zend_error(E_WARNING, "igbinary_unserialize_object_properties: unknown key type '%02x', position %zu", key_type, (size_t)IGB_BUFFER_OFFSET(igsd));
				return 1;
		}

		/* first add key into array so references can properly and not stack allocated zvals */
		/* Use NULL because inserting UNDEF into array does not add a new element */
		ZVAL_NULL(&v);
		zval *prototype_value = zend_hash_find(h, key_str);

#if PHP_VERSION_ID >= 70200
		/* If the visibility of a property has changed between serialization and unserialization, or if a private
		 * or protected property needs to be restored, but the serialized data was generated by a __serialize method
		 * while no __unserialize method exists in the class, the property value cannot be found during hydration
		 * in the object's hash table. The reason for this is that in these cases the property name in the serialized
		 * representation does not match the prefixed/mangled property name of the current class definition.
		 * To resolve this, an attempt is made to determine the correctly prefixed property name by performing a lookup
		 * with the unprefixed property name in the properties_info hash table of the class. This aligns the behavior
		 * to the serializer of PHP >= 7.2. */
		if (prototype_value == NULL) {
			zend_property_info *fallback_info = NULL;
			const char *unmangled_class = NULL;
			const char *unmangled_prop;
			size_t unmangled_prop_len;

			if (UNEXPECTED(zend_unmangle_property_name_ex(key_str, &unmangled_class, &unmangled_prop, &unmangled_prop_len) == FAILURE)) {
				zend_string_release(key_str);
				return 1;
			}

			if (unmangled_class == NULL) {
				fallback_info = zend_hash_find_ptr(&ce->properties_info, key_str);
			} else if (!strcmp(unmangled_class, "*") || !strcasecmp(unmangled_class, ZSTR_VAL(ce->name))) {
				fallback_info = zend_hash_str_find_ptr(&ce->properties_info, unmangled_prop, unmangled_prop_len);
			}

			if (fallback_info != NULL) {
#if PHP_VERSION_ID >= 80400
				if ((fallback_info->flags & ZEND_ACC_VIRTUAL)) {
					php_error_docref(NULL, E_WARNING,
						"Cannot unserialize value for virtual property %s::$%s",
						ZSTR_VAL(fallback_info->ce->name), unmangled_prop);
					zend_string_release(key_str);
					return 1;
				}
#endif
				zend_string_release(key_str);
				key_str = zend_string_copy(fallback_info->name);
				prototype_value = zend_hash_find(h, key_str);
			}
		}
#endif

#if PHP_VERSION_ID >= 70400
		zend_property_info *info = NULL;
#endif
		if (prototype_value != NULL) {
			if (Z_TYPE_P(prototype_value) == IS_INDIRECT) {
				/* This is a declared object property */
				prototype_value = Z_INDIRECT_P(prototype_value);
#if PHP_VERSION_ID >= 70400
				info = zend_get_typed_property_info_for_slot(Z_OBJ_P(z_deref), prototype_value);
				if (info) {
					if (Z_ISREF_P(prototype_value)) {
						/* If the value is overwritten, remove old type source from ref. */
						ZEND_REF_DEL_TYPE_SOURCE(Z_REF_P(prototype_value), info);
					}

					if (igsd->ref_props) {
						/* Remove old entry from ref_props table, if it exists. */
						zend_hash_index_del(
							igsd->ref_props, ((uintptr_t) prototype_value) >> ZEND_MM_ALIGNMENT_LOG2);
					}
				}
#endif
			}
			/* This is written to avoid the overhead of a second zend_hash_update call. See https://github.com/php/php-src/pull/5095 */
			/* Use igsd_addref_and_defer_dtor instead (like php-src), in case of gc causing issues. */
			/* Something already added a reference, so just defer the destructor */
			if (UNEXPECTED(igsd_defer_dtor(&igsd->deferred_dtor_tracker, prototype_value))) {
				zend_string_release(key_str);
				return 1;
			}
			/* Just override the original value directly */
			ZVAL_COPY_VALUE(prototype_value, &v);
			vp = prototype_value;
		} else {
#if PHP_VERSION_ID >= 80000
			/* ZEND_ACC_NO_DYNAMIC_PROPERTIES was introduced in php 8.0 but was largely used with zend_class_unserialize_deny, though external pecls might set this flag. */
			if (UNEXPECTED(ce->ce_flags & ZEND_ACC_NO_DYNAMIC_PROPERTIES)) {
				zend_throw_error(NULL, "Cannot create dynamic property %s::$%s in igbinary_unserialize",
					ZSTR_VAL(ce->name), zend_get_unmangled_property_name(key_str));
				zend_string_release(key_str);
				return 1;
			}
#endif
#if PHP_VERSION_ID >= 80200
			/* PHP 8.2 deprecated the creation of dynamic properties by default without `#[AllowDynamicProperties]`. */
			if (UNEXPECTED(!(ce->ce_flags & ZEND_ACC_ALLOW_DYNAMIC_PROPERTIES))) {
				php_error_docref(NULL, E_DEPRECATED, "Creation of dynamic property %s::$%s is deprecated",
					ZSTR_VAL(ce->name), zend_get_unmangled_property_name(key_str));
				if (UNEXPECTED(EG(exception))) {
					zend_string_release(key_str);
					return 1;
				}
			}
#endif
			if (!did_extend) {
				/* remaining_elements is at least one, because we're looping from n-1..0 */
				uint32_t remaining_elements = n + 1;
				/* Copied from var_unserializer.re. Need to ensure that IGB_REF_VAL doesn't point to invalid data. */
				/* Worst case: All remaining_elements of the added properties are dynamic. */
				zend_hash_extend(h, zend_hash_num_elements(h) + remaining_elements, (h->u.flags & HASH_FLAG_PACKED));
				did_extend = 1;
			}
			vp = zend_hash_add_new(h, key_str, &v);
		}

		zend_string_release(key_str);

		/* Should only be indirect for typed properties? */
		ZEND_ASSERT(Z_TYPE_P(vp) != IS_INDIRECT);

		if (UNEXPECTED(igbinary_unserialize_zval_fast(igsd, vp, WANT_CLEAR))) {
#if PHP_VERSION_ID >= 70400
			if (info) {
				/* The partially unserialized value may violate the type of the property */
				igbinary_unserialize_restore_prop_default(igsd, Z_OBJ_P(z_deref), info, vp);
			}
#endif
			return 1;
		}
#if PHP_VERSION_ID >= 70400
		if (UNEXPECTED(info)) {
			if (!zend_verify_prop_assignable_by_ref(info, vp, /* strict */ 1)) {
				igbinary_unserialize_restore_prop_default(igsd, Z_OBJ_P(z_deref), info, vp);
				return 1;
			}
			if (Z_ISREF_P(vp)) {
				ZEND_REF_ADD_TYPE_SOURCE(Z_REF_P(vp), info);
			} else {
				/* Remember to which property this slot belongs, so we can add a
				 * type source if it is turned into a reference lateron. */
				if (!igsd->ref_props) {
					igsd->ref_props = emalloc(sizeof(HashTable));
					zend_hash_init(igsd->ref_props, 8, NULL, NULL, 0);
				}
				zend_hash_index_update_ptr(
					igsd->ref_props, ((uintptr_t) vp) >> ZEND_MM_ALIGNMENT_LOG2, info);
			}
		}
#endif
	} while (n > 0);

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_object_ser */
/** Unserializes object's property array. This is used to serialize objects implementing Serializable -interface. */
static ZEND_COLD int igbinary_unserialize_object_ser(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, zend_class_entry *ce) {
	size_t n;
	int ret;
	php_unserialize_data_t var_hash;

	if (IGBINARY_IS_NOT_UNSERIALIZABLE(ce)) {
		zend_throw_exception_ex(NULL, 0, "Unserialization of '%s' is not allowed", ZSTR_VAL(ce->name));
		return 1;
	}

	if (t == igbinary_type_object_ser8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_ser: end-of-data");
			return 1;
		}
		n = igbinary_unserialize8(igsd);
	} else if (t == igbinary_type_object_ser16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_ser: end-of-data");
			return 1;
		}
		n = igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_object_ser32) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_object_ser: end-of-data");
			return 1;
		}
		n = igbinary_unserialize32(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_object_ser: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return 1;
	}

	if (IGB_NEEDS_MORE_DATA(igsd, n)) {
		zend_error(E_WARNING, "igbinary_unserialize_object_ser: end-of-data");
		return 1;
	}

	if (ce->unserialize == NULL) {
		zend_error(E_WARNING, "Class %s has no unserializer", ZSTR_VAL(ce->name));
		if (ce != PHP_IC_ENTRY) {
			/* Like unserialize() in php 8.6, don't create an instance of an existing class without its data. */
			return 1;
		}
		/* The class is missing or not allowed. Like unserialize(), create the incomplete object without the serialized data and continue. */
		if (UNEXPECTED(object_init_ex(z, ce) != SUCCESS)) {
			return 1;
		}
		igsd->buffer_ptr += n;
		return 0;
	}

	PHP_VAR_UNSERIALIZE_INIT(var_hash);
	ret = ce->unserialize(
		z,
		ce,
		(const unsigned char *)igsd->buffer_ptr,
		n,
		(zend_unserialize_data *)&var_hash
	);
	PHP_VAR_UNSERIALIZE_DESTROY(var_hash);

	if (ret != SUCCESS || EG(exception)) {
		return 1;
	}

	igsd->buffer_ptr += n;

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_object_enum_case */
#if PHP_VERSION_ID >= 80100
/** Unserializes object's property array. This is used to serialize objects implementing Serializable -interface. */
static int igbinary_unserialize_object_enum_case(struct igbinary_unserialize_data *igsd, zval *const z, zend_class_entry *ce) {
	if (UNEXPECTED(!(ce->ce_flags & ZEND_ACC_ENUM))) {
		zend_error(E_WARNING, "igbinary_unserialize_object_enum_case: Class '%s' is not an enum", ZSTR_VAL(ce->name));
		return 1;
	}
	if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
		zend_error(E_WARNING, "igbinary_unserialize_object_enum_case: end-of-data");
		return 1;
	}

	enum igbinary_type t = (enum igbinary_type)igbinary_unserialize8(igsd);
	zend_string *case_name;
	switch (t) {
		case igbinary_type_string8:
		case igbinary_type_string16:
		case igbinary_type_string32:
		case igbinary_type_string64:
			case_name = igbinary_unserialize_chararray(igsd, t, 1);
			break;
		default:
			case_name = igbinary_unserialize_string(igsd, t);
			break;
	}
	if (UNEXPECTED(!case_name)) {
		return 1;
	}

	zval *zv = zend_hash_find(CE_CONSTANTS_TABLE(ce), case_name);
	if (UNEXPECTED(!zv)) {
		zend_error(E_WARNING, "igbinary_unserialize_object_enum_case: Undefined constant %s::%s", ZSTR_VAL(ce->name), ZSTR_VAL(case_name));
		zend_string_release(case_name);
		return 1;
	}

	zend_class_constant *c = Z_PTR_P(zv);
	if (UNEXPECTED(!(ZEND_CLASS_CONST_FLAGS(c) & ZEND_CLASS_CONST_IS_CASE))) {
		zend_error(E_WARNING, "igbinary_unserialize_object_enum_case: %s::%s is not an enum case", ZSTR_VAL(ce->name), ZSTR_VAL(case_name));
		zend_string_release(case_name);
		return 1;
	}
	zend_string_release(case_name);
	zval *value = &c->value;
	if (Z_TYPE_P(value) == IS_CONSTANT_AST) {
		zval_update_constant_ex(value, c->ce);
		if (UNEXPECTED(EG(exception) != NULL)) {
			return 1;
		}
	}
	ZEND_ASSERT(Z_TYPE_P(value) == IS_OBJECT);
	/* increment the reference count and copy the enum case object into the constructed value. */
	ZVAL_COPY(z, value);

	return 0;
}
#endif
/* }}} */
/* {{{ igbinary_unserialize_allowed_class */
static bool igbinary_unserialize_allowed_class(struct igbinary_unserialize_data *igsd, zend_string *class_name) {
	zend_string *lcname;
	bool allowed;

	if (zend_hash_num_elements(igsd->allowed_classes) == 0) {
		return false;
	}
	lcname = zend_string_tolower(class_name);
	allowed = zend_hash_exists(igsd->allowed_classes, lcname);
	zend_string_release(lcname);
	return allowed;
}
/* }}} */
/* {{{ igbinary_unserialize_invalid_class_name */
static ZEND_COLD int igbinary_unserialize_invalid_class_name(struct igbinary_unserialize_data *igsd, zend_string *class_name) {
	zend_error(E_WARNING, "igbinary_unserialize_object: invalid class name, position %zu", (size_t)IGB_BUFFER_OFFSET(igsd));
	zend_string_release(class_name);
	return 1;
}
/* }}} */
/* {{{ igbinary_unserialize_object */
/** Unserialize an object.
 * @see ext/standard/var_unserializer.c in the php-src repo. Parts of this code are based on that.
 */
zend_always_inline static int igbinary_unserialize_object(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *z, int flags) {
	zend_class_entry *ce = NULL;

	size_t ref_n;

	zend_string *class_name;

	int r;

	bool incomplete_class = false;
	bool is_from_serialized_data = false;

	if (t == igbinary_type_object8 || t == igbinary_type_object16 || t == igbinary_type_object32) {
		class_name = igbinary_unserialize_chararray(igsd, t, 1);
	} else if (t == igbinary_type_object_id8 || t == igbinary_type_object_id16 || t == igbinary_type_object_id32) {
		class_name = igbinary_unserialize_string(igsd, t);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_object: unknown object type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return 1;
	}

	if (class_name == NULL) {
		return 1;
	}

	/* Like unserialize(), don't look up runtime definition keys nor names with a leading namespace separator */
	if (UNEXPECTED(ZSTR_LEN(class_name) == 0 || ZSTR_VAL(class_name)[0] == '\0' || ZSTR_VAL(class_name)[0] == '\\')) {
		return igbinary_unserialize_invalid_class_name(igsd, class_name);
	}

	do {
		zval user_func;
		zval retval;
		zval args[1];
#if PHP_VERSION_ID >= 80600
		zend_string *user_func_name;
#else
		const char* user_func_name;
#endif

		/* Like unserialize(), the allowed_classes option doesn't apply to enums */
		if (UNEXPECTED(igsd->allowed_classes != NULL)
		 && (IGB_NEEDS_MORE_DATA(igsd, 1) || igsd->buffer_ptr[0] != igbinary_type_enum_case)
		 && !igbinary_unserialize_allowed_class(igsd, class_name)) {
			if (UNEXPECTED(!igbinary_is_valid_class_name(class_name))) {
				return igbinary_unserialize_invalid_class_name(igsd, class_name);
			}
			incomplete_class = 1;
			ce = PHP_IC_ENTRY;
			break;
		}

		/* Try to find class directly */
		BG(serialize_lock)++;
		ce = zend_lookup_class(class_name);
		BG(serialize_lock)--;
		if (EXPECTED(ce != NULL)) {
			break;
		}
		if (UNEXPECTED(EG(exception))) {
			/* The autoloader threw */
			zend_string_release(class_name);
			return 1;
		}
		if (UNEXPECTED(!igbinary_is_valid_class_name(class_name))) {
			return igbinary_unserialize_invalid_class_name(igsd, class_name);
		}

		user_func_name = PG(unserialize_callback_func);
		/* Check for unserialize callback */
#if PHP_VERSION_ID >= 80600
		if ((user_func_name == NULL) || (ZSTR_LEN(user_func_name) == 0)) {
#else
		if ((user_func_name == NULL) || (user_func_name[0] == '\0')) {
#endif
			incomplete_class = 1;
			ce = PHP_IC_ENTRY;
			break;
		}

		/* Call unserialize callback */
#if PHP_VERSION_ID >= 80600
		ZVAL_STR(&user_func, zend_string_dup(user_func_name, false));
#else
		ZVAL_STRING(&user_func, user_func_name);
#endif
		ZVAL_STR(&args[0], class_name);
		BG(serialize_lock)++;
		r = call_user_function(CG(function_table), NULL, &user_func, &retval, 1, args);
		BG(serialize_lock)--;
		if (r != SUCCESS) {
			php_error_docref(NULL, E_WARNING, "defined (%s) but not found", Z_STRVAL(user_func));
			incomplete_class = 1;
			ce = PHP_IC_ENTRY;
			zval_ptr_dtor_nogc(&user_func);
			break;
		}
		/* FIXME: always safe? */
		zval_ptr_dtor(&retval);

		/* User function call may have raised an exception */
		if (EG(exception)) {
			zend_string_release_ex(class_name, 0);
			zval_ptr_dtor_str(&user_func);
			return 1;
		}

		/* The callback function may have defined the class */
		BG(serialize_lock)++;
		ce = zend_lookup_class(class_name);
		BG(serialize_lock)--;
		if (!ce) {
			/* Keep using our own copy of the name: the callback may have
			 * changed unserialize_callback_func, releasing the ini string */
			php_error_docref(NULL, E_WARNING, "Function %s() hasn't defined the class it was called for", Z_STRVAL(user_func));
			incomplete_class = true;
			ce = PHP_IC_ENTRY;
		}
		zval_ptr_dtor_str(&user_func);
	} while (0);

	if (IGBINARY_IS_NOT_UNSERIALIZABLE(ce)) {
		zend_throw_exception_ex(NULL, 0, "Unserialization of '%s' is not allowed", ZSTR_VAL(ce->name));
		zend_string_release(class_name);
		return 1;
	}

	/* add this to the list of unserialized references, get the index */
	if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
		zend_error(E_WARNING, "igbinary_unserialize_object: end-of-data");
		zend_string_release(class_name);
		return 1;
	}

	{
		/* The actual value of ref is unused. We use ref_n later in this function, after creating the object. */
		struct igbinary_value_ref ref = {{0}, 0};
		ref_n = igsd_append_ref(igsd, ref);
		if (UNEXPECTED(ref_n == SIZE_MAX)) {
			zend_string_release(class_name);
			return 1;
		}
	}

	t = (enum igbinary_type)igbinary_unserialize8(igsd);
	switch (t) {
		case igbinary_type_array8:
		case igbinary_type_array16:
		case igbinary_type_array32:
		{
			if (UNEXPECTED(ce->serialize != NULL && !IGBINARY_HAS_UNSERIALIZE(ce))) {
				/* Like unserialize(), only let Serializable classes be created by Serializable::unserialize() or __unserialize() */
				zend_error(E_WARNING, "Erroneous data format for unserializing '%s'", ZSTR_VAL(ce->name));
				r = 1;
				break;
			}
			if (UNEXPECTED(igbinary_unserialize_enter_nested(igsd))) {
				r = 1;
				break;
			}
			if (UNEXPECTED(object_init_ex(z, ce) != SUCCESS)) {
				php_error_docref(NULL, E_NOTICE, "igbinary unable to create object for class entry");
				r = 1;
				break;
			}
			if (incomplete_class) {
#if PHP_VERSION_ID >= 80000
				php_store_class_name(z, class_name);
#else
				php_store_class_name(z, ZSTR_VAL(class_name), ZSTR_LEN(class_name));
#endif
#if PHP_VERSION_ID >= 70400
			} else {
				if (IGBINARY_HAS_UNSERIALIZE(ce)) {
					ZEND_ASSERT(Z_TYPE_P(z) == IS_OBJECT);
					struct igbinary_value_ref *ref = &IGB_REF_VAL_2(igsd, ref_n);
					if ((flags & WANT_REF) != 0) {
						ZVAL_MAKE_REF(z);
						ref->reference.reference = Z_REF_P(z);
						ref->type = IG_REF_IS_REFERENCE;
					} else {
						ref->reference.object = Z_OBJ_P(z);
						ref->type = IG_REF_IS_OBJECT;
					}
					/* Unserialize the array as an array for a deferred call to __unserialize */
					zval param;
					zend_string_release(class_name);
					ZVAL_UNDEF(&param);
					r = igbinary_unserialize_array(igsd, t, &param, 0, false);
					ZVAL_DEREF(z);
					ZEND_ASSERT(Z_TYPE_P(z) == IS_OBJECT);
					if (UNEXPECTED(r)) {
						/* Like unserialize(), don't call the destructor of an object that won't be unserialized */
						GC_ADD_FLAGS(Z_OBJ_P(z), IS_OBJ_DESTRUCTOR_CALLED);
						igsd_defer_dtor(&igsd->deferred_dtor_tracker, &param);
						return 1;
					}
					igsd_defer_unserialize(igsd, Z_OBJ_P(z), param);
					igsd->cur_depth--;
					return 0;
				}
#endif
			}
			struct igbinary_value_ref *ref = &IGB_REF_VAL_2(igsd, ref_n);
			if ((flags & WANT_REF) != 0) {
				ZVAL_MAKE_REF(z);
				ref->reference.reference = Z_REF_P(z);
				ref->type = IG_REF_IS_REFERENCE;
			} else {
				ref->reference.object = Z_OBJ_P(z);
				ref->type = IG_REF_IS_OBJECT;
			}

			r = igbinary_unserialize_object_properties(igsd, t, z, ce);
			if (UNEXPECTED(r) && !incomplete_class && zend_hash_str_exists(&ce->function_table, "__wakeup", sizeof("__wakeup") - 1)) {
				/* Like unserialize(), don't call the destructor of an object whose __wakeup() won't be called */
				zval *z_deref = z;
				ZVAL_DEREF(z_deref);
				GC_ADD_FLAGS(Z_OBJ_P(z_deref), IS_OBJ_DESTRUCTOR_CALLED);
			}
			igsd->cur_depth--;
			break;
		}
		case igbinary_type_object_ser8:
		case igbinary_type_object_ser16:
		case igbinary_type_object_ser32:
		{
			is_from_serialized_data = true;
			/* FIXME will this break if z isn't an object? */
			r = igbinary_unserialize_object_ser(igsd, t, z, ce);
			if (r != 0) {
				break;
			}

			if (incomplete_class) {
#if PHP_VERSION_ID >= 80000
				php_store_class_name(z, class_name);
#else
				php_store_class_name(z, ZSTR_VAL(class_name), ZSTR_LEN(class_name));
#endif
			}
			struct igbinary_value_ref *ref = &IGB_REF_VAL_2(igsd, ref_n);
			if ((flags & WANT_REF) != 0) {
				ZVAL_MAKE_REF(z);
				ref->reference.reference = Z_REF_P(z);
				ref->type = IG_REF_IS_REFERENCE;
			} else {
				ref->reference.object = Z_OBJ_P(z);
				ref->type = IG_REF_IS_OBJECT;
			}
			break;
		}
		case igbinary_type_enum_case:
#if PHP_VERSION_ID >= 80100
			if (UNEXPECTED(incomplete_class)) {
				zend_error(E_WARNING, "igbinary_unserialize_object_enum_case: Class '%s' does not exist", ZSTR_VAL(class_name));
				zend_string_release(class_name);
				return 1;
			}
			zend_string_release(class_name);
			r = igbinary_unserialize_object_enum_case(igsd, z, ce);
			if (r) {
				return r;
			}

			struct igbinary_value_ref *ref = &IGB_REF_VAL_2(igsd, ref_n);
			if ((flags & WANT_REF) != 0) {
				ZVAL_MAKE_REF(z);
				ref->reference.reference = Z_REF_P(z);
				ref->type = IG_REF_IS_REFERENCE;
			} else {
				ref->reference.object = Z_OBJ_P(z);
				ref->type = IG_REF_IS_OBJECT;
			}
			return 0;
#else
			zend_error(E_WARNING, "igbinary_unserialize_object: Cannot unserialize enum cases prior to php 8.1 at position %zu", (size_t)IGB_BUFFER_OFFSET(igsd));
			r = 1;
#endif
			break;
		default:
			zend_error(E_WARNING, "igbinary_unserialize_object: unknown object inner type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
			r = 1;
	}
	zend_string_release(class_name);
	class_name = NULL;

	/* If unserialize was successful, defer the call to __wakeup if __wakeup exists for this object. */
	/* (But don't call __wakeup() if Serializable::unserialize was called */
	if (r == 0 && !is_from_serialized_data) {
		struct igbinary_value_ref *const ref = &IGB_REF_VAL_2(igsd, ref_n);
		zend_object *object;
		if (ref->type == IG_REF_IS_OBJECT) {
			object = ref->reference.object;
		} else if (EXPECTED(ref->type == IG_REF_IS_REFERENCE)) {
			/* May have created a reference while deserializing an object, if it was recursive. */
			zval ztemp = ref->reference.reference->val;
			if (UNEXPECTED(Z_TYPE(ztemp) != IS_OBJECT)) {
				zend_error(E_WARNING, "igbinary_unserialize_object preparing to __wakeup/__unserialize: got reference to non-object somehow (inner type '%02x', position %zu)", t, (size_t)IGB_BUFFER_OFFSET(igsd));
				return 1;
			}
			object = Z_OBJ(ztemp);
		} else {
			zend_error(E_WARNING, "igbinary_unserialize_object preparing to __wakeup/__unserialize: created non-object somehow (inner type '%02x', position %zu)", t, (size_t)IGB_BUFFER_OFFSET(igsd));
			return 1;
		}
		if (object->ce != PHP_IC_ENTRY) {
			if (zend_hash_str_exists(&object->ce->function_table, "__wakeup", sizeof("__wakeup") - 1)) {
				if (UNEXPECTED(igsd_defer_wakeup(igsd, object))) {
					return 1;
				}
			}
		}
	}

	return r;
}
/* }}} */
/* {{{ igbinary_unserialize_ref */
/** Unserializes an array or object by reference. */
zend_always_inline static int igbinary_unserialize_ref(struct igbinary_unserialize_data *igsd, enum igbinary_type t, zval *const z, int flags) {
	size_t n;

	if (t == igbinary_type_ref8 || t == igbinary_type_objref8) {
		if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
			zend_error(E_WARNING, "igbinary_unserialize_ref: end-of-data");
			return 1;
		}
		n = igbinary_unserialize8(igsd);
	} else if (t == igbinary_type_ref16 || t == igbinary_type_objref16) {
		if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
			zend_error(E_WARNING, "igbinary_unserialize_ref: end-of-data");
			return 1;
		}
		n = igbinary_unserialize16(igsd);
	} else if (t == igbinary_type_ref32 || t == igbinary_type_objref32) {
		if (IGB_NEEDS_MORE_DATA(igsd, 4)) {
			zend_error(E_WARNING, "igbinary_unserialize_ref: end-of-data");
			return 1;
		}
		n = igbinary_unserialize32(igsd);
	} else {
		zend_error(E_WARNING, "igbinary_unserialize_ref: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
		return 1;
	}

	if (n >= igsd->references_count) {
		zend_error(E_WARNING, "igbinary_unserialize_ref: invalid reference %zu >= %zu", (size_t)n, (size_t)igsd->references_count);
		return 1;
	}

	if (z != NULL) {
		/* FIXME: check with is refcountable or some such */
		zval_ptr_dtor(z);
		ZVAL_UNDEF(z);
	}

	struct igbinary_value_ref *ref_ptr = &IGB_REF_VAL_2(igsd, n);
	struct igbinary_value_ref ref = *ref_ptr;

	/**
	 * Permanently convert the zval in IGB_REF_VAL() into a IS_REFERENCE if it wasn't already one.
	 * TODO: Can there properly be multiple reference groups to an object?
	 * Similar to https://github.com/php/php-src/blob/master/ext/standard/var_unserializer.re , for "R:"
	 * Using `flags` because igbinary_unserialize_ref might be used both for copy on writes ($a = $b = [2]) and by PHP references($a = &$b).
	 */
	if ((flags & WANT_REF) != 0) {
		/* Want to create an IS_REFERENCE, not just to share the same value until modified. */
		switch (ref.type) {
		case IG_REF_IS_OBJECT:
			ZVAL_OBJ(z, ref.reference.object);
			Z_ADDREF_P(z);
			ZVAL_MAKE_REF(z); /* Convert original zval data to a reference */
			/* replace the entry in IGB_REF_VAL with a reference. */
			ref_ptr->reference.reference = Z_REF_P(z);
			ref_ptr->type = IG_REF_IS_REFERENCE;
			break;
		case IG_REF_IS_ARRAY:
			ZVAL_ARR(z, ref.reference.array);
			/* All arrays built by igbinary when unserializing are refcounted, except IG_REF_IS_EMPTY_ARRAY. */
			/* If they were not refcounted, the ZVAL_ARR call would probably also need to be changed. */
			Z_ADDREF_P(z);
			ZVAL_MAKE_REF(z); /* Convert original zval data to a reference */
			/* replace the entry in IGB_REF_VAL with a reference. */
			ref_ptr->reference.reference = Z_REF_P(z);
			ref_ptr->type = IG_REF_IS_REFERENCE;
			break;
#if PHP_VERSION_ID >= 70300
		case IG_REF_IS_EMPTY_ARRAY:
			ZVAL_EMPTY_ARRAY(z);
			ZVAL_MAKE_REF(z); /* Convert original zval data to a reference */
			/* replace the entry in IGB_REF_VAL with a reference. */
			ref_ptr->reference.reference = Z_REF_P(z);
			ref_ptr->type = IG_REF_IS_REFERENCE;
			break;
#endif
		case IG_REF_IS_REFERENCE:
			// This is already a reference, convert into reference count.
			ZVAL_REF(z, ref.reference.reference);
			Z_ADDREF_P(z);
			break;
		}
	} else {
		switch (ref.type) {
		case IG_REF_IS_OBJECT:
			ZVAL_OBJ(z, ref.reference.object);
			Z_ADDREF_P(z);
			break;
		case IG_REF_IS_ARRAY:
			ZVAL_ARR(z, ref.reference.array);
			Z_ADDREF_P(z);
			break;
#if PHP_VERSION_ID >= 70300
		case IG_REF_IS_EMPTY_ARRAY:
			ZVAL_EMPTY_ARRAY(z);
			break;
#endif
		case IG_REF_IS_REFERENCE:
			ZVAL_COPY(z, &(ref.reference.reference->val));
			break;
		}
	}

	return 0;
}
/* }}} */
/* {{{ igbinary_unserialize_zval */
/** Unserialize a zval of any serializable type (zval is PHP's internal representation of a value).
 *  The unserialize_max_depth ini setting is enforced when entering arrays and objects, like unserialize() does. */
static int igbinary_unserialize_zval(struct igbinary_unserialize_data *igsd, zval *const z, int flags) {
	enum igbinary_type t;

	zend_long tmp_long;
	double tmp_double;
	zend_string *tmp_str;

	if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
		zend_error(E_WARNING, "igbinary_unserialize_zval: end-of-data");
		return 1;
	}

	t = (enum igbinary_type)igbinary_unserialize8(igsd);

	switch (t) {
		case igbinary_type_ref:
			/* igbinary_serialize() never emits a reference to a reference: rejecting it keeps the recursion bounded by the depth of arrays and objects */
			if (UNEXPECTED(!IGB_NEEDS_MORE_DATA(igsd, 1) && igsd->buffer_ptr[0] == igbinary_type_ref)) {
				zend_error(E_WARNING, "igbinary_unserialize_zval: unexpected reference to a reference, position %zu", (size_t)IGB_BUFFER_OFFSET(igsd));
				return 1;
			}
			if (UNEXPECTED(igbinary_unserialize_zval(igsd, z, WANT_REF))) {
				return 1;
			}

			/* If it is already a ref, nothing to do */
			if (Z_ISREF_P(z)) {
				break;
			}

			const zend_uchar type = Z_TYPE_P(z);
			/* Permanently convert the zval in IGB_REF_VAL() into a IS_REFERENCE if it wasn't already one. */
			/* TODO: Support multiple reference groups to the same object */
			/* Similar to https://github.com/php/php-src/blob/master/ext/standard/var_unserializer.re , for "R:" */
			if (!Z_ISREF_P(z)) {
#if PHP_VERSION_ID >= 70400
				zend_property_info *info = NULL;
				if (igsd->ref_props) {
					info = zend_hash_index_find_ptr(igsd->ref_props, ((uintptr_t) z) >> ZEND_MM_ALIGNMENT_LOG2);
				}
#endif
				ZVAL_NEW_REF(z, z);
#if PHP_VERSION_ID >= 70400
				if (info) {
					ZEND_REF_ADD_TYPE_SOURCE(Z_REF_P(z), info);
				}
#endif
			}
			switch (type) {
				case IS_STRING:
				case IS_LONG:
				case IS_NULL:
				case IS_DOUBLE:
				case IS_FALSE:
				case IS_TRUE:
				{
					struct igbinary_value_ref ref;
					ref.reference.reference = Z_REF_P(z);
					ref.type = IG_REF_IS_REFERENCE;
					/* add the unserialized scalar to the list of unserialized references. Objects and arrays were already added in igbinary_unserialize_zval. */
					RETURN_1_IF_NON_ZERO(igsd_append_ref(igsd, ref) == SIZE_MAX);
					break;
				}
				default:
					break;
			}
			break;
		case igbinary_type_objref8:
		case igbinary_type_objref16:
		case igbinary_type_objref32:
		case igbinary_type_ref8:
		case igbinary_type_ref16:
		case igbinary_type_ref32:
			if (UNEXPECTED(igbinary_unserialize_ref(igsd, t, z, flags))) {
				return 1;
			}
			break;
		case igbinary_type_object8:
		case igbinary_type_object16:
		case igbinary_type_object32:
		case igbinary_type_object_id8:
		case igbinary_type_object_id16:
		case igbinary_type_object_id32:
			if (UNEXPECTED(igbinary_unserialize_object(igsd, t, z, flags))) {
				return 1;
			}
			break;
		case igbinary_type_array8:
		case igbinary_type_array16:
		case igbinary_type_array32:
			if (UNEXPECTED(igbinary_unserialize_array(igsd, t, z, flags, true))) {
				return 1;
			}
			break;
		case igbinary_type_string_empty:
			ZVAL_EMPTY_STRING(z);
			break;
		case igbinary_type_string_id8:
		case igbinary_type_string_id16:
		case igbinary_type_string_id32:
			tmp_str = igbinary_unserialize_string(igsd, t);
			if (UNEXPECTED(tmp_str == NULL)) {
				return 1;
			}
			ZVAL_STR(z, tmp_str);
			break;
		case igbinary_type_string8:
		case igbinary_type_string16:
		case igbinary_type_string32:
		case igbinary_type_string64:
			tmp_str = igbinary_unserialize_chararray(igsd, t, 0);
			if (UNEXPECTED(tmp_str == NULL)) {
				return 1;
			}
			ZVAL_STR(z, tmp_str);
			break;
		case igbinary_type_long8p:
			/* Manually inline igbinary_unserialize_long() for values from 0 to 255, because they're the most common among integers in many applications. */
			if (IGB_NEEDS_MORE_DATA(igsd, 1)) {
				zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
				return 1;
			}

			ZVAL_LONG(z, igbinary_unserialize8(igsd));
			break;
		case igbinary_type_long16p:
			/* Manually inline igbinary_unserialize_long() for values from 0 to 255, because they're the most common among integers in many applications. */
			if (IGB_NEEDS_MORE_DATA(igsd, 2)) {
				zend_error(E_WARNING, "igbinary_unserialize_long: end-of-data");
				return 1;
			}

			ZVAL_LONG(z, igbinary_unserialize16(igsd));
			break;
		case igbinary_type_long8n:
		case igbinary_type_long16n:
		case igbinary_type_long32p:
		case igbinary_type_long32n:
		case igbinary_type_long64p:
		case igbinary_type_long64n:
			if (UNEXPECTED(igbinary_unserialize_long(igsd, t, &tmp_long))) {
				return 1;
			}
			ZVAL_LONG(z, tmp_long);
			break;
		case igbinary_type_null:
			ZVAL_NULL(z);
			break;
		case igbinary_type_bool_false:
			ZVAL_BOOL(z, 0);
			break;
		case igbinary_type_bool_true:
			ZVAL_BOOL(z, 1);
			break;
		case igbinary_type_double:
			if (UNEXPECTED(igbinary_unserialize_double(igsd, &tmp_double))) {
				return 1;
			}
			ZVAL_DOUBLE(z, tmp_double);
			break;
		default:
			zend_error(E_WARNING, "igbinary_unserialize_zval: unknown type '%02x', position %zu", t, (size_t)IGB_BUFFER_OFFSET(igsd));
			return 1;
	}

	return 0;
}
/* }}} */

/*
 * Local variables:
 * tab-width: 2
 * c-basic-offset: 4
 * End:
 * vim600: noet sw=4 ts=4 fdm=marker
 * vim<600: noet sw=4 ts=4
 */
