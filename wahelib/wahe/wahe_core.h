enum wahe_eo_type
{
	WAHE_EO_MODULE_FUNC,
	WAHE_EO_CHAIN_INPUT_MSG
};

enum wahe_func_id
{
	WAHE_FUNC_NONE,
	WAHE_FUNC_MALLOC,
	WAHE_FUNC_REALLOC,
	WAHE_FUNC_FREE,

	WAHE_FUNC_INPUT,
	WAHE_FUNC_PROC_CMD,
	WAHE_FUNC_DRAW,
	WAHE_FUNC_PROC_IMAGE,
	WAHE_FUNC_PROC_SOUND,
	WAHE_FUNC_THREAD_ENTRY,

	WAHE_FUNC_COUNT
};

// The two enums above must match the names in those arrays (in wahe_core.c)
extern const char *wahe_eo_name[];
extern const char *wahe_func_name[];

enum wahe_module_type
{
	WAHE_MODULE_NONE,
	WAHE_MODULE_WASMTIME,
	WAHE_MODULE_WAMR,
	WAHE_MODULE_WASM_TO_NATIVE,
	WAHE_MODULE_NATIVE
};

// When Wasm modules are translated to native DLLs with wasm2native.dll, in builds defining WAHE_WASM2NATIVE
enum wahe_wasm2native_mode
{
	WAHE_WASM2NATIVE_OFF,		// Always use the WebAssembly runtime
	WAHE_WASM2NATIVE_CACHED,	// Use a translation that was already built, never build one
	WAHE_WASM2NATIVE_AUTO,		// Use a cached translation, otherwise use the runtime and build the translation in the background for the next launch
	WAHE_WASM2NATIVE_ALWAYS		// Use the translation, building it first if needed
};

// Per-module choice from the .wahe Module line
enum wahe_module_backend
{
	WAHE_BACKEND_DEFAULT,		// Follow the host's wasm2native mode
	WAHE_BACKEND_NATIVE,		// ", native": translate even 64-bit memory modules, waiting for the build if needed
	WAHE_BACKEND_SANDBOXED		// ", sandboxed": always use the WebAssembly runtime
};

typedef struct wahe_module_t wahe_module_t;

typedef struct
{
	uint8_t *memory_ptr;
	size_t *memory_size_addr;
} wahe_wasm_decomp_instance_info_t;

typedef struct
{
	void *instance;
	rl_mutex_t mutex;

	// Threads created with "Create thread with", in the slots after the configured runners
	wahe_module_t *module;
	size_t runner_id, thread_id, stack_alloc, tls_alloc, input_addr;
	void *thread_handle;
	char *thread_reply;
	int in_use, mutex_initialized, creating, joining;
} wahe_wasm_decomp_runner_t;

// Most threads a translated module can have running at once besides its configured runners
#ifndef WAHE_TRANSLATED_MAX_THREADS
  #define WAHE_TRANSLATED_MAX_THREADS 256
#endif

#ifdef WAHE_WASMTIME
typedef struct
{
	wahe_module_t *module;
	size_t runner_id;
	rl_mutex_t mutex;
	wasmtime_store_t *store;
	wasmtime_context_t *context;
	wasmtime_linker_t *linker;
	wasmtime_memory_t memory;
	wasmtime_global_t stack_pointer;
	wasmtime_func_t func[WAHE_FUNC_COUNT];
	size_t thread_id, stack_alloc, stack_start, stack_size, tls_alloc, input_addr;
	void *thread_handle;
	char *thread_reply;
	int creating, joining;
	size_t call_depth;
} wahe_wasmtime_runner_t;
#endif // WAHE_WASMTIME

#ifdef WAHE_WAMR
typedef struct
{
	wahe_module_t *module;
	size_t runner_id;
	rl_mutex_t mutex;
	wasm_module_inst_t module_inst;
	wasm_exec_env_t exec_env;
	wasm_function_inst_t func[WAHE_FUNC_COUNT];
	size_t thread_id, stack_alloc, stack_start, stack_size, tls_alloc, input_addr;
	void *thread_handle;
	char *thread_reply;
	int creating, joining;
} wahe_wamr_runner_t;
#endif // WAHE_WAMR

struct wahe_module_t
{
	int valid;
	char *module_name;
	char *wahe_name;
	int module_id;
	enum wahe_module_type type;
	rl_mutex_t mutex;
	void *parent_group;	// wahe_group_t *
	size_t runner_count;

	uint8_t *memory_ptr;
	size_t stack_base, data_end, heap_base, memory_size, memory_reserve_size, *memory_size_addr, *stack_ptr_addr, cita_time_addr;
	int8_t memory_bits, has_host_mem_access;
	uint32_t page_count_initial, page_count_max;

	// Specific to WASM modules
	#ifdef WAHE_WASMTIME
	wasm_engine_t *engine;
	wasmtime_module_t *module;
	wasmtime_sharedmemory_t *shared_memory;
	wahe_wasmtime_runner_t **runner;
	size_t initial_runner_count, next_thread_id;
	int thread_memory_safe, threads_stopping;
	int memory_is_shared;
	int memory_reclaim_pending;
	wasmtime_valkind_t address_type;
	#endif // WAHE_WASMTIME

	#ifdef WAHE_WAMR
	wasm_module_t wamr_module;
	wasm_memory_inst_t wamr_memory;
	uint8_t *wamr_module_buffer;
	size_t wamr_module_buffer_size;
	wahe_wamr_runner_t **wamr_runner;
	size_t initial_runner_count, next_thread_id;
	int thread_memory_safe, threads_stopping;
	int memory_is_shared;
	#endif // WAHE_WAMR

	// Specific to native modules
	void *native, *dl_func[WAHE_FUNC_COUNT];
	char *native_translation_path;	// wasm2native DLL loaded in place of the Wasm module, or NULL
	void *wasm_decomp_instance;
	wahe_wasm_decomp_runner_t *wasm_decomp_runner;	// Never reallocated, with room for WAHE_TRANSLATED_MAX_THREADS threads
	size_t decomp_initial_runner_count, decomp_runner_capacity, decomp_next_thread_id;
	int decomp_threads_stopping;
	void *(*wasm_decomp_instance_enter)(void *instance);
	void (*wasm_decomp_instance_leave)(void *previous);
	void (*wasm_decomp_instance_destroy)(void *instance);
	void *(*wasm_decomp_instance_global_address)(void *instance, size_t index);

	// Threads created by native modules (wahe_native_thread_t list)
	void *native_threads;
	size_t native_next_thread_id;
	int native_threads_stopping;
};

typedef struct
{
	int src_eo, dst_eo;
} wahe_connection_t;

enum wahe_cmd_target_type
{
	WAHE_CMD_TARGET_MODULE,
	WAHE_CMD_TARGET_HOST
};

enum wahe_host_cmd_result
{
	WAHE_HOST_CMD_NOT_HANDLED,
	WAHE_HOST_CMD_HANDLED,
	WAHE_HOST_CMD_RETURN
};

typedef enum wahe_host_cmd_result (*wahe_host_cmd_func_t)(wahe_module_t *ctx, const char **line, size_t *return_msg_addr);

typedef struct
{
	uint64_t hash;
	int word_count;
	uint64_t sequence;
	int runtime;
	enum wahe_cmd_target_type target_type;
	union
	{
		int module_id;
		wahe_host_cmd_func_t host_func;
	};
} wahe_cmd_reg_t;

typedef struct
{
	enum wahe_eo_type type;
	int module_id;
	enum wahe_func_id func_id;
	size_t runner_id;
	size_t dst_msg_addr, ret_msg_addr;

	// Command processors
	// If type is WAHE_EO_MODULE_FUNC the function can call wahe_run_command()
	// A cascade of module_proc_cmd() functions can filter the commands and their return messages
	int *cmd_proc_id;	// Module index for the command processor
	size_t cmd_proc_count, cmd_proc_as;
} wahe_exec_order_t;

typedef struct
{
	char *chain_name;
	void *parent_group;	// wahe_group_t *

	wahe_connection_t *connection;
	size_t conn_count, conn_as;

	wahe_exec_order_t *exec_order;
	size_t exec_order_count, exec_order_as;
	
	int current_eo, current_cmd_proc_id, current_func;
} wahe_chain_t;

typedef struct
{
	wahe_module_t *module;
	size_t module_count, module_as;

	wahe_chain_t *chain;
	size_t chain_count, chain_as;

	wahe_cmd_reg_t *cmd_reg;
	size_t cmd_reg_count, cmd_reg_as;
	rl_mutex_t cmd_reg_mutex;
	uint64_t cmd_reg_sequence;
	int max_cmd_word_count, host_commands_registered;

	uint8_t *cita_index;
	size_t cita_index_size;

	volatile int quit_requested;	// set by the Quit host command, hosts end their main loop once it's set
	wahe_module_t *main_chain_runner;	// a module that runs the main chain itself (Run main chain myself), which the host
					// then gives a turn (its input "Main chain turn") instead of running the main chain
} wahe_group_t;

extern _Thread_local wahe_chain_t *wahe_cur_chain;

extern void *wahe_virtual_memory_alloc(size_t commit_size, size_t reserve_size);
extern int wahe_virtual_memory_commit(void *memory, size_t commit_size);
extern int wahe_virtual_memory_decommit(void *memory, size_t commit_size, size_t previous_commit_size);
extern int wahe_virtual_memory_free(void *memory, size_t reserve_size);

extern size_t wahe_get_module_symbol_address(wahe_module_t *ctx, const char *symbol_name, int verbosity);
extern void wahe_get_module_func(wahe_module_t *ctx, const char *func_name, enum wahe_func_id func_id, int verbosity);
extern void wahe_init_all_module_symbols(wahe_module_t *ctx);
extern size_t call_module_malloc_on_runner(wahe_module_t *ctx, size_t runner_id, size_t size);
extern size_t call_module_realloc_on_runner(wahe_module_t *ctx, size_t runner_id, size_t address, size_t size);
extern void call_module_free_on_runner(wahe_module_t *ctx, size_t runner_id, size_t address);
extern char *call_module_func_on_runner(wahe_module_t *ctx, size_t runner_id, size_t message_addr, enum wahe_func_id func_id, int call_from_eo);
extern size_t call_module_malloc(wahe_module_t *ctx, size_t size);
extern size_t call_module_realloc(wahe_module_t *ctx, size_t address, size_t size);
extern void call_module_free(wahe_module_t *ctx, size_t address);
extern char *call_module_func(wahe_module_t *ctx, size_t message_addr, enum wahe_func_id func_id, int call_from_eo);

extern size_t module_vsprintf_alloc(wahe_module_t *ctx, const char *format, va_list args);
extern size_t module_sprintf_alloc(wahe_module_t *ctx, const char* format, ...);
extern char *wahe_send_input(wahe_module_t *ctx, const char *format, ...);
extern void wahe_register_host_commands(wahe_group_t *group);
extern void wahe_module_init(wahe_group_t *parent_group, int module_index, wahe_module_t *ctx, const char *path, size_t runner_count);
extern void wahe_module_init_with_backend(wahe_group_t *parent_group, int module_index, wahe_module_t *ctx, const char *path, size_t runner_count, enum wahe_module_backend backend);

// Host-wide wasm2native settings, NULL cache_dir meaning <appdata>/WAHE/native_cache and NULL lib_path meaning wasm2native.dll.
// Without a call the mode comes from the WAHE_WASM2NATIVE environment variable (off, cached, auto or always), auto by default.
extern void wahe_wasm2native_set_mode(enum wahe_wasm2native_mode mode, const char *cache_dir, const char *lib_path);
extern int wahe_wasm2native_parse_mode(const char *name, enum wahe_wasm2native_mode *mode);
extern void wahe_module_join_threads(wahe_module_t *ctx);
extern size_t wahe_get_module_memory_size(wahe_module_t *ctx);
// Call only after excluding all runners and host accesses to this module's memory
// Returns 1 on success or no pending work, or 0 on failure with reclamation still pending
extern int wahe_reclaim_module_memory(wahe_module_t *ctx);
extern void wahe_copy_between_memories(wahe_module_t *src_module, size_t src_addr, size_t copy_size, wahe_module_t *dst_module, size_t dst_addr);
extern size_t wahe_copy_message_between_modules_on_runner(wahe_module_t *src_module, const char *src_message, wahe_module_t *dst_module, size_t dst_runner_id);
extern size_t wahe_copy_message_between_modules(wahe_module_t *src_module, const char *src_message, wahe_module_t *dst_module);
extern size_t wahe_run_command_core(wahe_module_t *ctx, char *message);

extern char *wahe_run_command_with_id_native(wahe_module_t *ctx, char *message);
#ifdef WAHE_WASMTIME
extern wasm_trap_t *wahe_run_command(void *env, wasmtime_caller_t *caller, const wasmtime_val_t *arg, size_t arg_count, wasmtime_val_t *result, size_t result_count);
#endif // WAHE_WASMTIME
#ifdef WAHE_WAMR
extern void wahe_run_command_wamr(wasm_exec_env_t exec_env, uint64_t *args);
#endif // WAHE_WAMR
