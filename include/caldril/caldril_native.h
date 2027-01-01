/* Caldril host natives (Host ABI 3.0)
 *
 * A host implements sealed native interfaces that Caldril source declares:
 *
 *   native("sample.kernel", version = 1, grants = ["model"]) interface ISketch {
 *     fn AddLine(from: Point, to: Point) -> ISketch;          // symbol "ISketch.AddLine"
 *     native(name = "sketch.solve", grants = ["solve"]) fn Solve() -> Report;
 *     static fn Version() -> i32;                             // no receiver
 *   }
 *   let sketch: ISketch = create<ISketch>();                  // the host's factory
 *
 * A native interface may extend native interfaces (interface IBody : IShape);
 * a base method called on a derived receiver binds the base's symbol, and a
 * host object is an instance of every base of the interface it was made as.
 *
 * Registration. Before rill_machine_select_entry, the host registers each
 * library (rill_native_register) and grants the machine a subset of the
 * library's rights (rill_native_grant). A library is named, versioned, has a
 * rights domain of at most 32 named rights (right i is bit i), and offers
 * interfaces, each with an optional factory (create<T>()) and methods found by
 * symbol ("Interface.Method", or the declaration's native(name = ...)).
 *
 * Binding and refusal. rill_machine_select_entry binds every native the
 * program names, and checks every right it needs, before anything runs. A
 * missing library, a version that differs, a missing interface, factory or
 * method, slot kinds that differ, a right outside the library's domain, a
 * right the host requires that the declaration does not name, or a grant the
 * host did not give refuses the program (RILL_E_MODULE) with one diagnostic
 * naming every problem. Then each library's bind callback runs once; a
 * callback that returns text refuses the program with it. Bindings are eager.
 *
 * Grants. A native needs its interface's grants plus its own, as its
 * declaration names them; create<T>() needs the interface's. A native whose
 * declaration names no grant is ambient: registering the library is enough.
 * This ambient registration applies to the root. A child needs an explicit
 * spawn grant for the library, even when the required mask is zero, and a
 * call without all its required rights traps GrantMissing. A host object
 * cannot be sent to another isolate (the transfer traps InvalidTransfer).
 *
 * Type witnesses. A rill_type is a witness: a machine-wide number for one type
 * as the program declared it, valid from the bind until rill_machine_destroy.
 * The compiler supplies one for every type that crosses a native boundary,
 * records and classes with their field names and declared field types in the
 * module (its NATIVE_TYPES section), so the host reads names from the module
 * itself: exported or not, a union's arms by their exact types, a class by its
 * exact subclass. No debug information is needed at run time. A host resolves
 * the witnesses it cares about once, in its bind callback, and keeps them.
 *
 * Calls. A registered library's methods, factories and finalizers must be
 * safe for concurrent use by every execution context, including contexts
 * sharing one machine and its userdata. Calls run in the calling isolate's
 * execution context. The uint64_t callback context is passed by value.
 * The context and argument cells are valid only in that callback on that
 * thread (no collection runs inside it).
 * Exceptions must never cross this boundary; a callback reports failure by returning
 * rill_native_fail(...), which traps NativeFailed (RILL_TRAP_NATIVE_FAILED)
 * with the message.
 *
 * Values. A rill_value is a cell: a non-null scalar's bits (bool 0/1, i32 and
 * u8 in the low half, f32 and f64 as their IEEE bits, i64 whole), or a
 * reference in the low 32 bits (0 is null). A nullable scalar is a box.
 * References are opaque allocation identities: preserve all 32 bits and use
 * the value verbs, never extract a slot index or fabricate a reference.
 * VM-VAL-003 assigns bits 0..1 to kind, 2..21 to slot, 22..30 to generation;
 * bit 31 is zero. Slots retire after generation 511; a full collection may
 * recycle only after proving no handle remains. Borrowed cells must not be
 * retained beyond the call; keep host IDs/host references instead. A stale
 * value stays invalid after slot reuse; these bits are scoped to one isolate.
 *
 * Host objects. An instance of a native interface is a host object: a heap
 * cell holding the library, the interface it was made as, and the host's
 * 64-bit id. Within an isolate, one library and id is one object: rill_new_host
 * with an id whose cell is still alive returns that cell, so a host object handed out twice is
 * the same reference (as that interface or a base of it, or rill_new_host
 * fails). Its
 * cell belongs to the isolate, so it outlives the fiber that made it. The library's finaliser runs once per cell:
 * when that isolate's collector frees it or when its heap is torn down.
 * The finalizer receives the host id. Hosts can encode isolate identity in
 * that id or use library-wide unique ids when cleanup needs to tell objects
 * in different isolates apart. A host that counts references counts one per
 * finaliser call.
 *
 * The run's result. An exported entry may return an instance of a native
 * interface; the host reads it with rill_machine_result (library, host id and
 * interface witness) once the machine has exited and before it is destroyed.
 * The destroy then finalises that cell like any other, so a host that keeps
 * the result holds its own reference to the object first.
 */

#ifndef RILL_NATIVE_H
#define RILL_NATIVE_H

#include "caldril/caldril_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The trap a failing native raises (rill_exit_record.trap_code). */
#define RILL_TRAP_NATIVE_FAILED 29u

typedef uint64_t rill_native_call; /* Opaque callback context. Zero is invalid. */
typedef uint64_t rill_value;
typedef uint32_t rill_type; /* a type witness; 0 is no type */

/* ---- Registration ---- */

/* A method, a factory: 0 on success; anything else traps NativeFailed. */
typedef int (*rill_native_fn)(void* userdata, rill_native_call call);
/* After binding: NULL accepts the program, text refuses it (copied at once).
 * `library` is this library's index, the order of registration. */
typedef const char* (*rill_native_bind_fn)(void* userdata, const rill_machine* machine,
                                           uint32_t library);
/* A host object the collector freed, or one alive when the machine is destroyed. */
typedef void (*rill_native_finalize_fn)(void* userdata, uint64_t host_id);

typedef struct rill_native_method {
  const char* symbol;       /* "Interface.Method", or the declaration's native(name = ...) */
  const char* slots;        /* "<return>:<parameters>", the receiver included, e.g. "i:oo";
                               NULL accepts any. v void, z bool, i i32, b u8, l i64, f f32,
                               d f64, s string or string choice, a array, o any other
                               reference (a nullable scalar included).
                               S (result only) exact non-null string array,
                               returned with rill_native_return_string_array. */
  uint32_t required_rights; /* rights of the library's domain this method needs */
  rill_native_fn call;
  void* userdata;
} rill_native_method;

typedef struct rill_native_interface {
  const char* name;         /* the interface's name as declared, e.g. "ISketch" */
  uint32_t required_rights; /* needed by every method and by create<T>() */
  rill_native_fn create;    /* create<T>(); NULL offers no factory */
  void* create_userdata;
  const rill_native_method* methods;
  size_t method_count;
} rill_native_interface;

typedef int (*rill_native_isolate_open_fn)(void* userdata, uint32_t isolate, void** instance);
typedef void (*rill_native_isolate_close_fn)(void* userdata, uint32_t isolate, void* instance);
typedef void (*rill_native_isolate_finalize_fn)(void* userdata, void* instance, uint64_t host_id);

typedef struct rill_native_library {
  uint32_t struct_size;      /* sizeof(rill_native_library) */
  const char* name;          /* e.g. "sample.kernel" */
  uint32_t version;          /* must equal the declaration's version */
  const char* const* rights; /* the rights domain; right i is bit i (at most 32) */
  size_t right_count;
  const rill_native_interface* interfaces;
  size_t interface_count;
  rill_native_finalize_fn finalize; /* optional */
  rill_native_bind_fn bind;         /* optional */
  void* userdata;                   /* passed to bind and the lifecycle callbacks */
  /* ABI 3.4 optional tail. Open is called on the granted isolate's context
   * before its guest runs. Nonzero refuses; the caller still owns any
   * resources from that failed open. Close follows all object finalizers,
   * even when a successful open supplies NULL. A returned root host object
   * keeps its library's instance through machine destruction.
   * isolate_finalize replaces finalize, with NULL if there is no open hook. */
#ifdef __cplusplus
  rill_native_isolate_open_fn isolate_open = nullptr;
  rill_native_isolate_close_fn isolate_close = nullptr;
  rill_native_isolate_finalize_fn isolate_finalize = nullptr;
#else
  rill_native_isolate_open_fn isolate_open;
  rill_native_isolate_close_fn isolate_close;
  rill_native_isolate_finalize_fn isolate_finalize;
#endif
} rill_native_library;

/* Register a library with a machine before rill_machine_select_entry.
 * Everything is copied except the userdata pointers. One registration per
 * library name. */
RILL_HOST_API rill_status rill_native_register(rill_machine* machine,
                                               const rill_native_library* library);

/* Register before prepare. Bind runs during prepare. The host keeps the
 * registered callbacks and default userdata alive for any machine using them. */
RILL_HOST_API rill_status rill_program_native_register(rill_program* program,
                                                       const rill_native_library* library);

/* For a Ready machine made from a prepared program. The pointer, including
 * NULL, replaces this library's default userdata for all calls and finalizers.
 * The host keeps it alive for that machine. */
RILL_HOST_API rill_status rill_native_set_userdata(rill_machine* machine, const char* library,
                                                   void* userdata);

/* Grant the machine rights of a registered library (a second grant replaces
 * the first). Rights outside the library's domain are refused. */
RILL_HOST_API rill_status rill_native_grant(rill_machine* machine, const char* library,
                                            uint32_t rights);

/* ---- Bindings (after a successful rill_machine_select_entry) ---- */

#define RILL_NATIVE_CREATE 1u /* create<T>(): no symbol, no receiver */
#define RILL_NATIVE_STATIC 2u /* a static native: no receiver */

typedef struct rill_native_binding {
  uint32_t struct_size;       /* sizeof(rill_native_binding), set by the caller */
  uint32_t library;           /* index, the order of registration */
  const char* interface_name; /* valid until the machine is destroyed */
  const char* symbol;         /* "" for a factory */
  uint32_t flags;             /* RILL_NATIVE_CREATE, RILL_NATIVE_STATIC */
  uint32_t arity;             /* arguments, the receiver included */
  rill_type result;
} rill_native_binding;

/* Every native the program names, bound: one entry per distinct native a
 * module names. rill_native_call_binding says which one a call is. */
RILL_HOST_API size_t rill_native_binding_count(const rill_machine* machine);
RILL_HOST_API rill_status rill_native_binding_get(const rill_machine* machine, size_t index,
                                                  rill_native_binding* out);
/* A binding's argument witness; argument 0 of a method is its receiver. */
RILL_HOST_API rill_type rill_native_binding_arg(const rill_machine* machine, size_t index,
                                                size_t argument);

/* ---- Type witnesses (after a successful rill_machine_select_entry) ---- */

typedef enum rill_type_kind {
  RILL_TYPE_NONE = 0,
  RILL_TYPE_VOID,
  RILL_TYPE_BOOL,
  RILL_TYPE_I32,
  RILL_TYPE_U8,
  RILL_TYPE_I64,
  RILL_TYPE_F32,
  RILL_TYPE_F64,
  RILL_TYPE_STRING,
  RILL_TYPE_ARRAY,
  RILL_TYPE_RECORD,
  RILL_TYPE_CLASS,
  RILL_TYPE_UNION,
  RILL_TYPE_CHOICE,
  RILL_TYPE_NATIVE, /* a native interface */
  RILL_TYPE_TUPLE,
  RILL_TYPE_OBJECT,
  RILL_TYPE_OTHER,
  RILL_TYPE_MAP /* Std.Map<K, V>; its items are K and V */
} rill_type_kind;

/* One past the largest witness; witnesses are 1 .. count - 1. */
RILL_HOST_API rill_type rill_native_type_count(const rill_machine* machine);
RILL_HOST_API rill_type_kind rill_native_type_kind(const rill_machine* machine, rill_type type);
RILL_HOST_API int rill_native_type_nullable(const rill_machine* machine, rill_type type);
/* A record's, class's or native interface's name ("Ns.Name"), or a class a
 * template stamped, or a map, by its display name (module, namespace, name,
 * arity and arguments, e.g. "Std.Std.SourceDictionary`1<OutlinePoint>");
 * "" otherwise. Valid until the machine is destroyed. */
RILL_HOST_API const char* rill_native_type_name(const rill_machine* machine, rill_type type);
/* A union's members, a record's or class's fields (a class's inherited fields
 * first, a class a template stamps included, e.g. Std.SourceDictionary<T>),
 * a tuple's elements, a map's key and value types; an array's element. */
RILL_HOST_API size_t rill_native_type_items(const rill_machine* machine, rill_type type);
RILL_HOST_API rill_type rill_native_type_item(const rill_machine* machine, rill_type type,
                                              size_t index);
/* A record's or class's field name, by the index rill_native_type_item uses;
 * NULL when there is none. */
RILL_HOST_API const char* rill_native_type_field(const rill_machine* machine, rill_type type,
                                                 size_t index);
/* A string choice's texts. */
RILL_HOST_API size_t rill_native_type_choices(const rill_machine* machine, rill_type type);
RILL_HOST_API const char* rill_native_type_choice(const rill_machine* machine, rill_type type,
                                                  size_t index);

/* ---- The call ---- */

RILL_HOST_API const rill_machine* rill_native_call_machine(rill_native_call call);
/* The calling isolate's ID within the machine's execution (root = 1).
 * Returns 0 for an invalid context. Available with "native-isolates" (3.4). */
RILL_HOST_API uint32_t rill_native_call_isolate(rill_native_call call);
/* The called library's instance in this isolate, or NULL. The context is
 * valid only during the callback. Available with "native-isolates" (3.4). */
RILL_HOST_API void* rill_native_call_instance(rill_native_call call);
/* The binding this call is (rill_native_binding_get). */
/* Invocation ancestry, outermost first, including spawn-time ancestors. IDs
 * are copied scalars, never heap references. The last pair owns this call;
 * frame IDs are non-reused within a fiber. Valid only during the callback. */
RILL_HOST_API size_t rill_native_call_frame_count(rill_native_call call);
RILL_HOST_API int rill_native_call_frame(rill_native_call call, size_t index,
                                        int32_t* fiber_id, uint64_t* frame_id);

RILL_HOST_API size_t rill_native_call_binding(rill_native_call call);
RILL_HOST_API size_t rill_native_arg_count(rill_native_call call);
RILL_HOST_API rill_value rill_native_arg(rill_native_call call, size_t index);
RILL_HOST_API rill_type rill_native_arg_type(rill_native_call call, size_t index);
RILL_HOST_API rill_type rill_native_result_type(rill_native_call call);
/* Every string in a reference result must be well-formed UTF-8. */
RILL_HOST_API void rill_native_return(rill_native_call call, rill_value value);
/* ABI 3.0, feature "native-string-array" (CONTRACT-NATIVES-008).
 * Set an S result from count byte lengths and their concatenated UTF-8 bytes.
 * Lengths must sum to byte_count. Each element is validated separately.
 * NULL is allowed for lengths if count is zero and for bytes if byte_count
 * is zero. The buffers are borrowed until this verb returns. Returns zero on
 * success. A failed copy leaves no heap allocations or result. */
RILL_HOST_API int rill_native_return_string_array(rill_native_call call, const char* bytes,
                                                size_t byte_count, const size_t* lengths, size_t count);
/* Set the failure message and return the status a callback returns. */
RILL_HOST_API int rill_native_fail(rill_native_call call, const char* message);

/* ---- Reading (0 on success unless stated) ---- */

RILL_HOST_API int rill_value_is_null(rill_value value); /* 1 when null */
/* A box's payload cell. */
RILL_HOST_API int rill_value_unbox(rill_native_call call, rill_value value, rill_value* out);
/* A string's UTF-8 bytes, valid during the call; NULL when not a string. */
RILL_HOST_API const char* rill_value_string(rill_native_call call, rill_value value,
                                            size_t* length);
RILL_HOST_API int rill_value_length(rill_native_call call, rill_value array, size_t* out);
RILL_HOST_API int rill_value_element(rill_native_call call, rill_value array, size_t index,
                                     rill_value* out);
/* A record's or class instance's field, by its witness's field index. */
RILL_HOST_API int rill_value_field(rill_native_call call, rill_value value, rill_type type,
                                   size_t field, rill_value* out);
/* Which member of a union witness the value is. */
RILL_HOST_API int rill_value_member(rill_native_call call, rill_value value,
                                    rill_type union_type, size_t* member);
/* The exact witness of a record, class instance or host object (a subclass of
 * the declared class, the interface a host object was made as); 0 when the
 * program has no witness for it. */
RILL_HOST_API rill_type rill_value_type(rill_native_call call, rill_value value);
RILL_HOST_API int rill_value_host_id(rill_native_call call, rill_value value,
                                     uint64_t* out);

/* A Std.Map<K, V> by its witness (RILL_TYPE_MAP): how many entries, and the
 * index-th live entry's key and value, in insertion order. */
RILL_HOST_API int rill_value_map_length(rill_native_call call, rill_value map,
                                        rill_type map_type, size_t* out);
RILL_HOST_API int rill_value_map_entry(rill_native_call call, rill_value map,
                                       rill_type map_type, size_t index, rill_value* key,
                                       rill_value* value);

/* ---- Building (0 on success) ---- */

/* Copy a UTF-8 string, including any zero bytes. The heap limits are checked
 * before reading the bytes. A counted drive charges 8 + ceil(length / 16)
 * units before validation and copy. Ill-formed UTF-8 causes NativeFailed
 * even if the callback returns success. */
RILL_HOST_API int rill_new_string(rill_native_call call, const char* text, size_t length,
                                  rill_value* out);
RILL_HOST_API int rill_new_array(rill_native_call call, rill_type array_type, size_t length,
                                 rill_value* out);
RILL_HOST_API int rill_array_set(rill_native_call call, rill_value array, size_t index,
                                 rill_value value);
/* A record, a tuple, or a class instance with no constructor run; its fields zero. */
RILL_HOST_API int rill_new_record(rill_native_call call, rill_type type, rill_value* out);
RILL_HOST_API int rill_record_set(rill_native_call call, rill_value record, rill_type type,
                                  size_t field, rill_value value);
RILL_HOST_API int rill_box(rill_native_call call, rill_type scalar_type, rill_value payload,
                           rill_value* out);
/* An empty Std.Map<K, V> of a map witness, and an entry appended to it.
 * Keys must be distinct; a string key already present is refused. */
RILL_HOST_API int rill_new_map(rill_native_call call, rill_type map_type, rill_value* out);
RILL_HOST_API int rill_map_add(rill_native_call call, rill_value map, rill_type map_type,
                               rill_value key, rill_value value);
/* A host object of a native interface witness, with the host's id. */
RILL_HOST_API int rill_new_host(rill_native_call call, rill_type native_type, uint64_t host_id,
                                rill_value* out);

/* Return an object owned by another registered library. The library index is
 * supplied by its bind callback. The target must register the native interface.
 * Identity and finalization belong to that library; allocation stays in root. */
RILL_HOST_API int rill_new_host_in_library(rill_native_call call, rill_type native_type,
                                          uint32_t library, uint64_t host_id, rill_value* out);

/* ---- The run's result ---- */

typedef enum rill_result_kind {
  RILL_RESULT_NONE = 0,        /* void, null, or the run did not return */
  RILL_RESULT_SCALAR = 1,      /* value is the whole cell (an i64 or f64 included) */
  RILL_RESULT_HOST_OBJECT = 2, /* library, host_id and type are the object's */
  RILL_RESULT_REFERENCE = 3    /* another reference: not readable after the run */
} rill_result_kind;

typedef struct rill_exit_result {
  uint32_t struct_size; /* sizeof(rill_exit_result), set by the caller */
  uint32_t kind;        /* rill_result_kind */
  uint32_t value_kind;  /* rill_type_kind of the entry's declared return type */
  uint32_t library;     /* a host object's library, the order of registration */
  rill_value value;     /* a scalar's cell */
  uint64_t host_id;     /* a host object's id */
  rill_type type;       /* a host object's interface witness */
} rill_exit_result;

/* The value the entry returned, once the machine has exited (rill_machine_run
 * returned, or a step reported RILL_DRIVE_EXITED) and until it is destroyed;
 * RILL_E_STATE before. */
RILL_HOST_API rill_status rill_machine_result(const rill_machine* machine, rill_exit_result* out);

#ifdef __cplusplus
}
#endif

#endif /* RILL_NATIVE_H */
