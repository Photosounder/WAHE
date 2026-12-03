#ifdef WAHE_WASMTIME
static void wahe_delete_thread_runner(wahe_module_t *ctx, wahe_wasmtime_runner_t *runner)
{
	// Free guest allocations on the calling runner after the worker has stopped
	call_module_free(ctx, runner->input_addr);
	call_module_free(ctx, runner->tls_alloc);
	call_module_free(ctx, runner->stack_alloc);

	// Remove the stable object before destroying its store and host resources
	rl_mutex_lock(&ctx->mutex);
	ctx->runner[runner->runner_id] = NULL;
	rl_mutex_unlock(&ctx->mutex);
	if (runner->linker)
		wasmtime_linker_delete(runner->linker);
	if (runner->store)
		wasmtime_store_delete(runner->store);
	rl_mutex_destroy(&runner->mutex);
	free(runner->thread_reply);
	free(runner);
}

static int wahe_init_thread_exports(wahe_module_t *ctx, wahe_wasmtime_runner_t *runner)
{
	// Resolve only the new instance's handles without touching running stores
	for (int i = WAHE_FUNC_MALLOC; i < WAHE_FUNC_COUNT; i++)
	{
		// Match the standard exported callback names to their store-specific handles
		char name[64];
		snprintf(name, sizeof(name), "module_%s", i == WAHE_FUNC_INPUT ? "message_input" : wahe_func_name[i]);
		wasmtime_extern_t item;
		if (wasmtime_linker_get(runner->linker, runner->context, "", 0, name, strlen(name), &item) &&
			item.kind == WASMTIME_EXTERN_FUNC)
			runner->func[i] = item.of.func;
	}

	// Require the normal address-to-address text callback ABI
	if (!runner->func[WAHE_FUNC_THREAD_ENTRY].store_id)
		return 0;
	wasm_functype_t *type = wasmtime_func_type(runner->context, &runner->func[WAHE_FUNC_THREAD_ENTRY]);
	const wasm_valtype_vec_t *params = wasm_functype_params(type), *results = wasm_functype_results(type);
	wasm_valkind_t address_kind = ctx->address_type == WASMTIME_I32 ? WASM_I32 : WASM_I64;
	int valid = params->size == 1 && results->size == 1 &&
		wasm_valtype_kind(params->data[0]) == address_kind && wasm_valtype_kind(results->data[0]) == address_kind;
	wasm_functype_delete(type);
	return valid;
}

static int wahe_init_thread_tls(wahe_module_t *ctx, wahe_wasmtime_runner_t *runner)
{
	// Require LLVM's TLS metadata so hidden thread-local state cannot go undetected
	wasmtime_extern_t size_export, align_export, init_export;
	if (!wasmtime_linker_get(runner->linker, runner->context, "", 0, "__tls_size", 10, &size_export))
		return 0;
	if (size_export.kind != WASMTIME_EXTERN_GLOBAL)
		return 0;
	wasmtime_val_t value;
	wasmtime_global_get(runner->context, &size_export.of.global, &value);
	size_t size = wasmtime_val_get_address(value);
	if (!size)
		return 1;

	// Allocate an independently aligned TLS block on the module heap
	if (!wasmtime_linker_get(runner->linker, runner->context, "", 0, "__tls_align", 11, &align_export) ||
		align_export.kind != WASMTIME_EXTERN_GLOBAL ||
		!wasmtime_linker_get(runner->linker, runner->context, "", 0, "__wasm_init_tls", 15, &init_export) ||
		init_export.kind != WASMTIME_EXTERN_FUNC)
		return 0;
	wasmtime_global_get(runner->context, &align_export.of.global, &value);
	size_t align = wasmtime_val_get_address(value);
	size_t address_max = ctx->address_type == WASMTIME_I32 ? UINT32_MAX : SIZE_MAX;
	if (!align || (align & (align-1)) || size > address_max - (align-1))
		return 0;
	runner->tls_alloc = call_module_malloc(ctx, size + align-1);
	if (!runner->tls_alloc)
		return 0;
	size_t tls_addr = (runner->tls_alloc + align-1) & ~(align-1);

	// Initialize the private TLS base before entering any C callback on this runner
	wasmtime_val_t argument = wasmtime_val_set_address(ctx, tls_addr);
	wasm_trap_t *trap = NULL;
	wasmtime_error_t *error = wasmtime_func_call(runner->context, &init_export.of.func, &argument, 1, NULL, 0, &trap);
	if (error || trap)
	{
		// Preserve diagnostics for an invalid TLS initializer
		fprint_wasmtime_error(ctx, runner, error, trap);
		return 0;
	}
	return 1;
}

#ifdef _WIN32
static unsigned __stdcall wahe_thread_main(void *argument)
#else
static void *wahe_thread_main(void *argument)
#endif
{
	// Enter the dedicated runner without borrowing a chain's mutable execution state
	wahe_wasmtime_runner_t *runner = argument;
	wahe_cur_wasmtime_runner = runner;
	wahe_cur_chain = NULL;
	char *reply = call_module_func_on_runner(runner->module, runner->runner_id, runner->input_addr, WAHE_FUNC_THREAD_ENTRY, 0);
	if (reply)
		runner->thread_reply = make_string_copy(reply);
	wahe_cur_wasmtime_runner = NULL;
	return 0;
}

static size_t wahe_create_module_thread(wahe_module_t *ctx, size_t stack_size, const char *message, const char **failure)
{
	// Accept only instances whose memory can safely be shared by additional runners
	*failure = "requires imported shared memory with passive data segments";
	if (!ctx->valid || ctx->type != WAHE_MODULE_WASMTIME || !ctx->thread_memory_safe)
		return 0;
	*failure = "stack size must be positive and representable";
	size_t address_max = ctx->address_type == WASMTIME_I32 ? UINT32_MAX : SIZE_MAX;
	if (!stack_size || stack_size > address_max - 30)
		return 0;
	stack_size = (stack_size + 15) & ~(size_t) 15;

	// Serialize runner publication and creation against joins and shutdown
	rl_mutex_lock(&ctx->mutex);
	*failure = "module is shutting down";
	if (ctx->threads_stopping)
	{
		// Leave the registry unchanged once shutdown has started
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	*failure = "thread identifiers exhausted";
	if (!ctx->next_thread_id)
	{
		// Never recycle a public thread ID into a stale handle
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}

	// Reuse empty runner slots or extend the pointer array without moving live runners
	size_t slot = ctx->initial_runner_count;
	while (slot < ctx->runner_count && ctx->runner[slot])
		slot++;
	*failure = "host allocation failed";
	if (slot == ctx->runner_count)
	{
		// Grow only the registry of pointers while every store keeps its original identity
		if (slot == SIZE_MAX / sizeof(*ctx->runner))
		{
			rl_mutex_unlock(&ctx->mutex);
			return 0;
		}
		wahe_wasmtime_runner_t **array = realloc(ctx->runner, (slot+1) * sizeof(*array));
		if (!array)
		{
			rl_mutex_unlock(&ctx->mutex);
			return 0;
		}
		ctx->runner = array;
		ctx->runner[slot] = NULL;
		ctx->runner_count++;
	}
	wahe_wasmtime_runner_t *runner = calloc(1, sizeof(*runner));
	if (!runner)
	{
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	ctx->runner[slot] = runner;
	runner->runner_id = slot;
	runner->thread_id = ctx->next_thread_id++;
	runner->creating = 1;
	rl_mutex_init(&runner->mutex);
	rl_mutex_unlock(&ctx->mutex);

	// Allocate only the usable stack size when the module allocator provides alignment
	*failure = "module stack allocation failed";
	size_t stack_alloc = call_module_malloc(ctx, stack_size);
	if (stack_alloc && (stack_alloc & 15))
	{
		// Retry with padding only when the first allocation cannot be used directly
		call_module_free(ctx, stack_alloc);
		stack_alloc = call_module_malloc(ctx, stack_size + 15);
	}
	runner->stack_alloc = stack_alloc;
	runner->stack_size = stack_size;
	if (stack_alloc)
	{
		// Keep the allocation base for freeing while aligning the stack's usable start
		runner->stack_start = (stack_alloc + 15) & ~(size_t) 15;
		size_t memory_size = wahe_get_module_memory_size(ctx);
		if (runner->stack_start > memory_size || stack_size > memory_size - runner->stack_start ||
			runner->stack_start > address_max || stack_size > address_max - runner->stack_start)
			stack_alloc = 0;
		else
			memset(ctx->memory_ptr + runner->stack_start, WAHE_STACK_BLANK_PATTERN, stack_size);
	}

	// Initialize the independent store, stack and TLS without rerunning reactor constructors
	int initialized = 0;
	if (stack_alloc)
	{
		// Initialize the runner lock even when later instantiation fails
		*failure = "runner initialization failed";
		initialized = wahe_init_wasmtime_runner(ctx, runner);
	}
	if (initialized)
	{
		// Resolve the worker callback and LLVM TLS before copying the entry message
		*failure = "module_thread_entry must have the usual text callback signature";
		initialized = wahe_init_thread_exports(ctx, runner);
		if (initialized)
		{
			*failure = "TLS initialization failed; export __tls_size, __tls_align and __wasm_init_tls";
			initialized = wahe_init_thread_tls(ctx, runner);
		}
		if (initialized)
		{
			// Copy the opaque input into shared module memory owned until join
			*failure = "entry message allocation failed";
			size_t length = strlen(message) + 1;
			runner->input_addr = call_module_malloc(ctx, length);
			initialized = runner->input_addr != 0;
			if (initialized)
				memcpy(ctx->memory_ptr + runner->input_addr, message, length);
		}
	}

	// Start one OS thread after its full guest context is ready
	if (initialized)
	{
		*failure = "OS thread creation failed";
		#ifdef _WIN32
		runner->thread_handle = (void *) _beginthreadex(NULL, 0, wahe_thread_main, runner, 0, NULL);
		initialized = runner->thread_handle != NULL;
		#else
		pthread_t *handle = malloc(sizeof(*handle));
		initialized = handle && pthread_create(handle, NULL, wahe_thread_main, runner) == 0;
		if (initialized)
			runner->thread_handle = handle;
		else
			free(handle);
		#endif
	}
	size_t id = initialized ? runner->thread_id : 0;
	if (!initialized)
		wahe_delete_thread_runner(ctx, runner);
	else
	{
		// Publish the join handle only after the OS thread has been created successfully
		rl_mutex_lock(&ctx->mutex);
		runner->creating = 0;
		rl_mutex_unlock(&ctx->mutex);
	}
	return id;
}

static int wahe_join_module_thread(wahe_module_t *ctx, size_t id, char **reply, const char **failure)
{
	// Claim the thread once without holding a module lock during its execution
	*failure = "unknown thread ID or thread already being joined";
	*reply = NULL;
	rl_mutex_lock(&ctx->mutex);
	wahe_wasmtime_runner_t *runner = NULL;
	for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
		if (ctx->runner[i] && ctx->runner[i]->thread_id == id && !ctx->runner[i]->creating && !ctx->runner[i]->joining)
			runner = ctx->runner[i];
	if (runner == wahe_cur_wasmtime_runner && runner)
	{
		// Reject self-joins rather than waiting forever
		*failure = "a thread cannot join itself";
		runner = NULL;
	}
	if (runner)
		runner->joining = 1;
	rl_mutex_unlock(&ctx->mutex);
	if (!runner)
		return 0;

	// Wait for completion and release the platform's joinable thread handle
	#ifdef _WIN32
	int joined = WaitForSingleObject(runner->thread_handle, INFINITE) == WAIT_OBJECT_0;
	if (joined)
		CloseHandle(runner->thread_handle);
	#else
	int joined = pthread_join(*(pthread_t *) runner->thread_handle, NULL) == 0;
	if (joined)
		free(runner->thread_handle);
	#endif
	if (!joined)
	{
		// Leave the handle joinable after an OS-level wait failure
		rl_mutex_lock(&ctx->mutex);
		runner->joining = 0;
		rl_mutex_unlock(&ctx->mutex);
		*failure = "OS thread join failed";
		return 0;
	}

	// Transfer the copied result before freeing the worker's stack on a different runner
	*reply = runner->thread_reply;
	runner->thread_reply = NULL;
	wahe_delete_thread_runner(ctx, runner);
	return 1;
}
#endif

#ifdef WAHE_WAMR
static void wahe_delete_thread_runner(wahe_module_t *ctx, wahe_wamr_runner_t *runner)
{
	// Free guest allocations through a surviving runner after the worker has stopped
	call_module_free(ctx, runner->input_addr);
	call_module_free(ctx, runner->tls_alloc);

	// Remove the stable runner object before destroying its WAMR child instance
	rl_mutex_lock(&ctx->mutex);
	ctx->wamr_runner[runner->runner_id] = NULL;
	rl_mutex_unlock(&ctx->mutex);
	if (runner->exec_env)
		wasm_runtime_destroy_spawned_exec_env(runner->exec_env);
	rl_mutex_destroy(&runner->mutex);
	free(runner->thread_reply);
	free(runner);
}

static int wahe_init_thread_exports(wahe_module_t *ctx, wahe_wamr_runner_t *runner)
{
	// Resolve only the new WAMR child instance's exported callbacks
	for (int i = WAHE_FUNC_MALLOC; i < WAHE_FUNC_COUNT; i++)
	{
		// Match the standard exported callback names
		char name[64];
		snprintf(name, sizeof(name), "module_%s", i == WAHE_FUNC_INPUT ? "message_input" : wahe_func_name[i]);
		runner->func[i] = wasm_runtime_lookup_function(runner->module_inst, name);
	}

	// Require the normal address-to-address worker callback ABI
	return wahe_wamr_validate_address_function(ctx, runner, WAHE_FUNC_THREAD_ENTRY, 1, 1);
}

#ifdef _WIN32
static unsigned __stdcall wahe_thread_main(void *argument)
#else
static void *wahe_thread_main(void *argument)
#endif
{
	// Enter the dedicated WAMR runner without borrowing a chain's mutable state
	wahe_wamr_runner_t *runner = argument;
	wahe_cur_wamr_runner = runner;
	wahe_cur_chain = NULL;
	char *reply = call_module_func_on_runner(runner->module, runner->runner_id,
		runner->input_addr, WAHE_FUNC_THREAD_ENTRY, 0);
	if (reply)
		runner->thread_reply = make_string_copy(reply);
	wahe_cur_wamr_runner = NULL;
	return 0;
}

static size_t wahe_create_module_thread(wahe_module_t *ctx, size_t stack_size, const char *message, const char **failure)
{
	// Accept only WAMR instances whose bounded shared memory can support children
	*failure = "requires WAMR shared memory with a maximum";
	if (!ctx->valid || ctx->type != WAHE_MODULE_WAMR || !ctx->thread_memory_safe)
		return 0;

	// Reject memory64 workers when the selected WAMR lacks auxiliary-stack discovery
	*failure = "this WAMR build cannot create memory64 auxiliary stacks";
	if (ctx->memory_bits == 64 && !WAHE_WAMR_MEMORY64_THREADS)
		return 0;
	*failure = "stack size must be positive and representable";
	size_t address_max = ctx->memory_bits == 32 ? UINT32_MAX : SIZE_MAX;
	if (!stack_size || stack_size > address_max - 15)
		return 0;
	stack_size = (stack_size + 15) & ~(size_t) 15;

	// Require the linked auxiliary stack to satisfy the requested minimum
	*failure = "requested stack exceeds the module's linked WAMR auxiliary stack";
	if (!ctx->stack_base || ctx->data_end < ctx->stack_base || stack_size > ctx->stack_base)
		return 0;

	// Serialize runner publication and creation against joins and shutdown
	rl_mutex_lock(&ctx->mutex);
	*failure = "module is shutting down";
	if (ctx->threads_stopping)
	{
		// Leave the registry unchanged once shutdown has started
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	*failure = "thread identifiers exhausted";
	if (!ctx->next_thread_id)
	{
		// Never recycle a public thread ID into a stale handle
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}

	// Reuse empty runner slots or extend the pointer registry
	size_t slot = ctx->initial_runner_count;
	while (slot < ctx->runner_count && ctx->wamr_runner[slot])
		slot++;
	*failure = "host allocation failed";
	if (slot == ctx->runner_count)
	{
		// Grow only the registry while every child object keeps its original address
		if (slot == SIZE_MAX / sizeof(*ctx->wamr_runner))
		{
			rl_mutex_unlock(&ctx->mutex);
			return 0;
		}
		wahe_wamr_runner_t **array = realloc(ctx->wamr_runner, (slot + 1) * sizeof(*array));
		if (!array)
		{
			rl_mutex_unlock(&ctx->mutex);
			return 0;
		}
		ctx->wamr_runner = array;
		ctx->wamr_runner[slot] = NULL;
		ctx->runner_count++;
	}
	wahe_wamr_runner_t *runner = calloc(1, sizeof(*runner));
	if (!runner)
	{
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	ctx->wamr_runner[slot] = runner;
	runner->module = ctx;
	runner->runner_id = slot;
	runner->thread_id = ctx->next_thread_id++;
	runner->stack_size = stack_size;
	runner->creating = 1;
	rl_mutex_init(&runner->mutex);
	rl_mutex_unlock(&ctx->mutex);

	// Spawn a WAMR child instance that shares memory and owns independent globals
	*failure = "WAMR child creation failed; enable thread manager, shared memory and heap auxiliary stacks";
	wahe_wamr_runner_t *parent_runner = wahe_cur_wamr_runner && wahe_cur_wamr_runner->module == ctx ?
		wahe_cur_wamr_runner : ctx->wamr_runner[0];
	runner->exec_env = wasm_runtime_spawn_exec_env(parent_runner->exec_env);
	int initialized = runner->exec_env != NULL;
	if (initialized)
	{
		// Attach stable WAHE identities to the spawned execution environment
		runner->module_inst = wasm_runtime_get_module_inst(runner->exec_env);
		wasm_runtime_set_custom_data(runner->module_inst, ctx);
		wasm_runtime_set_user_data(runner->exec_env, runner);

		// Blank the auxiliary stack before initializing independent LLVM TLS
		*failure = "WAMR auxiliary stack initialization failed";
		initialized = wahe_wamr_blank_aux_stack(ctx, runner);

		// Resolve the worker callback and initialize independent LLVM TLS
		if (initialized)
		{
			*failure = "module_thread_entry must have the usual text callback signature";
			initialized = wahe_init_thread_exports(ctx, runner);
		}
		if (initialized)
		{
			*failure = "TLS initialization failed; export __tls_size, __tls_align and __wasm_init_tls";
			initialized = wahe_wamr_init_thread_tls(ctx, runner, 1);
		}
		if (initialized)
		{
			// Copy the opaque input into shared module memory owned until join
			*failure = "entry message allocation failed";
			size_t length = strlen(message) + 1;
			runner->input_addr = call_module_malloc(ctx, length);
			initialized = runner->input_addr != 0;
			if (initialized)
				memcpy(ctx->memory_ptr + runner->input_addr, message, length);
		}
	}

	// Start one OS thread after its WAMR child context is complete
	if (initialized)
	{
		*failure = "OS thread creation failed";
		#ifdef _WIN32
		runner->thread_handle = (void *) _beginthreadex(NULL, 0, wahe_thread_main, runner, 0, NULL);
		initialized = runner->thread_handle != NULL;
		#else
		pthread_t *handle = malloc(sizeof(*handle));
		initialized = handle && pthread_create(handle, NULL, wahe_thread_main, runner) == 0;
		if (initialized)
			runner->thread_handle = handle;
		else
			free(handle);
		#endif
	}
	size_t id = initialized ? runner->thread_id : 0;
	if (!initialized)
		wahe_delete_thread_runner(ctx, runner);
	else
	{
		// Publish the join handle only after the OS thread exists
		rl_mutex_lock(&ctx->mutex);
		runner->creating = 0;
		rl_mutex_unlock(&ctx->mutex);
	}
	return id;
}

static int wahe_join_module_thread(wahe_module_t *ctx, size_t id, char **reply, const char **failure)
{
	// Claim the WAMR worker once without holding the registry lock while waiting
	*failure = "unknown thread ID or thread already being joined";
	*reply = NULL;
	rl_mutex_lock(&ctx->mutex);
	wahe_wamr_runner_t *runner = NULL;
	for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
		if (ctx->wamr_runner[i] && ctx->wamr_runner[i]->thread_id == id &&
			!ctx->wamr_runner[i]->creating && !ctx->wamr_runner[i]->joining)
			runner = ctx->wamr_runner[i];
	if (runner == wahe_cur_wamr_runner && runner)
	{
		// Reject self-joins rather than waiting forever
		*failure = "a thread cannot join itself";
		runner = NULL;
	}
	if (runner)
		runner->joining = 1;
	rl_mutex_unlock(&ctx->mutex);
	if (!runner)
		return 0;

	// Wait for completion and release the platform's joinable thread handle
	#ifdef _WIN32
	int joined = WaitForSingleObject(runner->thread_handle, INFINITE) == WAIT_OBJECT_0;
	if (joined)
		CloseHandle(runner->thread_handle);
	#else
	int joined = pthread_join(*(pthread_t *) runner->thread_handle, NULL) == 0;
	if (joined)
		free(runner->thread_handle);
	#endif
	if (!joined)
	{
		// Leave the handle joinable after an OS-level wait failure
		rl_mutex_lock(&ctx->mutex);
		runner->joining = 0;
		rl_mutex_unlock(&ctx->mutex);
		*failure = "OS thread join failed";
		return 0;
	}

	// Transfer the copied reply before destroying the WAMR child instance
	*reply = runner->thread_reply;
	runner->thread_reply = NULL;
	wahe_delete_thread_runner(ctx, runner);
	return 1;
}
#endif

// Threads of translated (wasm-to-native) modules, each running in its own translated instance sharing the module's memory

static void wahe_delete_translated_thread(wahe_module_t *ctx, wahe_wasm_decomp_runner_t *runner)
{
	// Free guest allocations on the calling runner after the worker has stopped
	if (runner->input_addr)
		call_module_free(ctx, runner->input_addr);
	if (runner->tls_alloc)
		call_module_free(ctx, runner->tls_alloc);
	if (runner->stack_alloc)
		call_module_free(ctx, runner->stack_alloc);
	if (runner->instance)
		ctx->wasm_decomp_instance_destroy(runner->instance);
	free(runner->thread_reply);

	// Release the slot while keeping its mutex for the next thread to use it
	rl_mutex_lock(&ctx->mutex);
	runner->instance = NULL;
	runner->thread_id = runner->stack_alloc = runner->tls_alloc = runner->input_addr = 0;
	runner->thread_handle = NULL;
	runner->thread_reply = NULL;
	runner->creating = runner->joining = runner->in_use = 0;
	rl_mutex_unlock(&ctx->mutex);
}

#ifdef _WIN32
static unsigned __stdcall wahe_translated_thread_main(void *argument)
#else
static void *wahe_translated_thread_main(void *argument)
#endif
{
	// Run the module's thread entry on the worker's own runner
	wahe_wasm_decomp_runner_t *runner = argument;
	wahe_cur_chain = NULL;
	char *reply = call_module_func_on_runner(runner->module, runner->runner_id, runner->input_addr, WAHE_FUNC_THREAD_ENTRY, 0);
	if (reply)
		runner->thread_reply = make_string_copy(reply);
	return 0;
}

static size_t wahe_create_translated_thread(wahe_module_t *ctx, size_t stack_size, const char *message, const char **failure)
{
	// Require shared memory, the runner ABI and the thread entry point
	void *(*create_runner)(void *) = dynlib_find_symbol(ctx->native, "wasm_decomp_instance_create_runner");
	int8_t *shared_memory = dynlib_find_symbol(ctx->native, "wasm_decomp_memory_is_shared");
	size_t *stack_index = dynlib_find_symbol(ctx->native, "wasm_decomp_stack_pointer_global_index");
	*failure = "requires a translated module with shared memory, an exported stack pointer and module_thread_entry";
	if (!ctx->valid || ctx->wasm_decomp_runner == NULL || create_runner == NULL || shared_memory == NULL || !*shared_memory ||
		stack_index == NULL || ctx->dl_func[WAHE_FUNC_THREAD_ENTRY] == NULL)
		return 0;
	*failure = "stack size must be positive and representable";
	size_t address_max = ctx->memory_bits == 32 ? UINT32_MAX : SIZE_MAX;
	if (!stack_size || stack_size > address_max - 30)
		return 0;
	stack_size = (stack_size + 15) & ~(size_t) 15;

	// Claim a free slot after the configured runners
	rl_mutex_lock(&ctx->mutex);
	*failure = "module is shutting down";
	if (ctx->decomp_threads_stopping)
	{
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	size_t slot = ctx->decomp_initial_runner_count;
	while (slot < ctx->decomp_runner_capacity && ctx->wasm_decomp_runner[slot].in_use)
		slot++;
	*failure = "too many threads, see WAHE_TRANSLATED_MAX_THREADS";
	if (slot == ctx->decomp_runner_capacity || !ctx->decomp_next_thread_id)
	{
		rl_mutex_unlock(&ctx->mutex);
		return 0;
	}
	wahe_wasm_decomp_runner_t *runner = &ctx->wasm_decomp_runner[slot];
	if (!runner->mutex_initialized)
	{
		rl_mutex_init(&runner->mutex);
		runner->mutex_initialized = 1;
	}
	runner->in_use = runner->creating = 1;
	runner->module = ctx;
	runner->runner_id = slot;
	runner->thread_id = ctx->decomp_next_thread_id++;
	if (slot >= ctx->runner_count)
		ctx->runner_count = slot + 1;
	rl_mutex_unlock(&ctx->mutex);

	// Create the instance with its own globals and give it a stack on the module heap
	int initialized = 0;
	*failure = "translated runner creation failed";
	runner->instance = create_runner(ctx->wasm_decomp_instance);
	void *stack_pointer = runner->instance ? ctx->wasm_decomp_instance_global_address(runner->instance, *stack_index) : NULL;
	if (stack_pointer)
	{
		*failure = "module stack allocation failed";
		runner->stack_alloc = call_module_malloc(ctx, stack_size + 15);
		size_t stack_start = (runner->stack_alloc + 15) & ~(size_t) 15;
		size_t memory_size = wahe_get_module_memory_size(ctx);
		if (runner->stack_alloc && stack_start <= memory_size && stack_size <= memory_size - stack_start && stack_start + stack_size <= address_max)
		{
			// Fill the stack with the blank pattern and point the stack pointer at its top
			memset(ctx->memory_ptr + stack_start, WAHE_STACK_BLANK_PATTERN, stack_size);
			if (ctx->memory_bits == 32)
				*(uint32_t *) stack_pointer = stack_start + stack_size;
			else
				*(uint64_t *) stack_pointer = stack_start + stack_size;
			*failure = "TLS initialization failed; export __tls_size, __tls_align and __wasm_init_tls";
			initialized = wahe_init_translated_tls(ctx, slot, 1, &runner->tls_alloc);
		}
	}

	// Copy the opaque input into shared module memory owned until join
	if (initialized)
	{
		*failure = "entry message allocation failed";
		size_t length = strlen(message) + 1;
		runner->input_addr = call_module_malloc(ctx, length);
		initialized = runner->input_addr != 0;
		if (initialized)
			memcpy(ctx->memory_ptr + runner->input_addr, message, length);
	}

	// Start one OS thread after its full guest context is ready
	if (initialized)
	{
		*failure = "OS thread creation failed";
		#ifdef _WIN32
		runner->thread_handle = (void *) _beginthreadex(NULL, 0, wahe_translated_thread_main, runner, 0, NULL);
		initialized = runner->thread_handle != NULL;
		#else
		pthread_t *handle = malloc(sizeof(*handle));
		initialized = handle && pthread_create(handle, NULL, wahe_translated_thread_main, runner) == 0;
		if (initialized)
			runner->thread_handle = handle;
		else
			free(handle);
		#endif
	}
	size_t id = initialized ? runner->thread_id : 0;
	if (!initialized)
		wahe_delete_translated_thread(ctx, runner);
	else
	{
		// Publish the join handle only after the OS thread has been created successfully
		rl_mutex_lock(&ctx->mutex);
		runner->creating = 0;
		rl_mutex_unlock(&ctx->mutex);
	}
	return id;
}

static int wahe_join_translated_thread(wahe_module_t *ctx, size_t id, char **reply, const char **failure)
{
	// Claim the thread once without holding a module lock during its execution
	*failure = "unknown thread ID or thread already being joined";
	*reply = NULL;
	rl_mutex_lock(&ctx->mutex);
	wahe_wasm_decomp_runner_t *runner = NULL;
	for (size_t i = ctx->decomp_initial_runner_count; ctx->wasm_decomp_runner && i < ctx->decomp_runner_capacity; i++)
	{
		wahe_wasm_decomp_runner_t *r = &ctx->wasm_decomp_runner[i];
		if (r->in_use && r->thread_id == id && !r->creating && !r->joining)
			runner = r;
	}
	if (runner && wahe_cur_native_module == ctx && wahe_cur_native_runner_id == runner->runner_id)
	{
		// Reject self-joins rather than waiting forever
		*failure = "a thread cannot join itself";
		runner = NULL;
	}
	if (runner)
		runner->joining = 1;
	rl_mutex_unlock(&ctx->mutex);
	if (!runner)
		return 0;

	// Wait for completion and release the platform's joinable thread handle
	#ifdef _WIN32
	int joined = WaitForSingleObject(runner->thread_handle, INFINITE) == WAIT_OBJECT_0;
	if (joined)
		CloseHandle(runner->thread_handle);
	#else
	int joined = pthread_join(*(pthread_t *) runner->thread_handle, NULL) == 0;
	if (joined)
		free(runner->thread_handle);
	#endif
	if (!joined)
	{
		// Leave the handle joinable after an OS-level wait failure
		rl_mutex_lock(&ctx->mutex);
		runner->joining = 0;
		rl_mutex_unlock(&ctx->mutex);
		*failure = "OS thread join failed";
		return 0;
	}

	// Transfer the copied result before freeing the worker's resources on the calling runner
	*reply = runner->thread_reply;
	runner->thread_reply = NULL;
	wahe_delete_translated_thread(ctx, runner);
	return 1;
}

static size_t wahe_translated_thread_id(wahe_module_t *ctx)
{
	// Identify the dynamically created worker running on this OS thread, 0 for the configured runners
	if (ctx->type != WAHE_MODULE_WASM_TO_NATIVE || ctx->wasm_decomp_runner == NULL || wahe_cur_native_module != ctx)
		return 0;
	return ctx->wasm_decomp_runner[wahe_cur_native_runner_id].thread_id;
}

static void wahe_join_translated_threads(wahe_module_t *ctx)
{
	// Prevent new workers, then ask the running ones to stop
	if (wahe_translated_thread_id(ctx))
	{
		fprintf_rl(stderr, "Cannot shut down threads of module %s from one of its workers\n", ctx->module_name);
		return;
	}
	rl_mutex_lock(&ctx->mutex);
	ctx->decomp_threads_stopping = 1;
	int notify = 0;
	for (size_t i = ctx->decomp_initial_runner_count; i < ctx->decomp_runner_capacity; i++)
		if (ctx->wasm_decomp_runner[i].in_use)
			notify = 1;
	rl_mutex_unlock(&ctx->mutex);
	if (notify && ctx->dl_func[WAHE_FUNC_INPUT])
		wahe_send_input(ctx, "Stop threads");

	for (;;)
	{
		// Join each unclaimed worker while respecting concurrent joins
		size_t id = 0, remaining = 0;
		rl_mutex_lock(&ctx->mutex);
		for (size_t i = ctx->decomp_initial_runner_count; i < ctx->decomp_runner_capacity; i++)
		{
			wahe_wasm_decomp_runner_t *r = &ctx->wasm_decomp_runner[i];
			if (r->in_use)
			{
				remaining++;
				if (!r->creating && !r->joining)
					id = r->thread_id;
			}
		}
		rl_mutex_unlock(&ctx->mutex);
		if (!remaining)
			return;
		if (id)
		{
			// Discard the optional result during shutdown
			char *reply = NULL;
			const char *failure;
			if (wahe_join_translated_thread(ctx, id, &reply, &failure))
				free(reply);
		}
		else
		{
			// Let in-flight joins finish without spinning on the registry
			#ifdef _WIN32
			Sleep(1);
			#else
			usleep(1000);
			#endif
		}
	}
}

// Threads of native modules: OS threads calling the module's module_thread_entry() directly in the shared process memory

typedef struct wahe_native_thread_t
{
	wahe_module_t *module;
	size_t thread_id;
	char *message, *reply;
	void *thread_handle;
	int creating, joining;
	struct wahe_native_thread_t *next;
} wahe_native_thread_t;

static _Thread_local wahe_native_thread_t *wahe_cur_native_thread = NULL;

#ifdef _WIN32
static unsigned __stdcall wahe_native_thread_main(void *argument)
#else
static void *wahe_native_thread_main(void *argument)
#endif
{
	// Run the entry with the message as a plain pointer, keeping a copy of the reply for the join
	wahe_native_thread_t *thread = argument;
	wahe_cur_native_thread = thread;
	wahe_cur_chain = NULL;
	char *reply = call_module_func_on_runner(thread->module, 0, (size_t) thread->message, WAHE_FUNC_THREAD_ENTRY, 0);
	if (reply)
		thread->reply = make_string_copy(reply);
	wahe_cur_native_thread = NULL;
	return 0;
}

static void wahe_free_native_thread(wahe_native_thread_t *thread)
{
	free(thread->message);
	free(thread->reply);
	free(thread);
}

static void wahe_unlink_native_thread(wahe_module_t *ctx, wahe_native_thread_t *thread)
{
	// Remove the record from the module's list under its lock
	rl_mutex_lock(&ctx->mutex);
	wahe_native_thread_t **link = (wahe_native_thread_t **) &ctx->native_threads;
	while (*link && *link != thread)
		link = &(*link)->next;
	if (*link)
		*link = thread->next;
	rl_mutex_unlock(&ctx->mutex);
}

static size_t wahe_create_native_thread(wahe_module_t *ctx, size_t stack_size, const char *message, const char **failure)
{
	*failure = "requires a native module exporting module_thread_entry";
	if (!ctx->valid || ctx->type != WAHE_MODULE_NATIVE || ctx->dl_func[WAHE_FUNC_THREAD_ENTRY] == NULL)
		return 0;

	// Native code needs more stack than a Wasm module's linear-memory stack, so small requests are raised
	if (stack_size < 256 << 10)
		stack_size = 256 << 10;

	wahe_native_thread_t *thread = calloc(1, sizeof(wahe_native_thread_t));
	*failure = "thread record allocation failed";
	if (thread == NULL)
		return 0;
	thread->module = ctx;
	thread->message = make_string_copy(message);
	thread->creating = 1;

	// Publish the record unless the module is shutting down
	rl_mutex_lock(&ctx->mutex);
	*failure = "module is shutting down";
	if (ctx->native_threads_stopping || thread->message == NULL)
	{
		rl_mutex_unlock(&ctx->mutex);
		wahe_free_native_thread(thread);
		return 0;
	}
	thread->thread_id = ++ctx->native_next_thread_id;
	thread->next = ctx->native_threads;
	ctx->native_threads = thread;
	rl_mutex_unlock(&ctx->mutex);

	// Start the OS thread with the requested stack
	int started;
	#ifdef _WIN32
	thread->thread_handle = (void *) _beginthreadex(NULL, (unsigned) stack_size, wahe_native_thread_main, thread, 0, NULL);
	started = thread->thread_handle != NULL;
	#else
	pthread_t *handle = malloc(sizeof(*handle));
	pthread_attr_t attr;
	started = handle && pthread_attr_init(&attr) == 0;
	if (started)
	{
		pthread_attr_setstacksize(&attr, stack_size);
		started = pthread_create(handle, &attr, wahe_native_thread_main, thread) == 0;
		pthread_attr_destroy(&attr);
	}
	if (started)
		thread->thread_handle = handle;
	else
		free(handle);
	#endif
	if (!started)
	{
		*failure = "OS thread creation failed";
		wahe_unlink_native_thread(ctx, thread);
		wahe_free_native_thread(thread);
		return 0;
	}

	// Make the thread joinable only once it exists
	size_t id = thread->thread_id;
	rl_mutex_lock(&ctx->mutex);
	thread->creating = 0;
	rl_mutex_unlock(&ctx->mutex);
	return id;
}

static int wahe_join_native_thread(wahe_module_t *ctx, size_t id, char **reply, const char **failure)
{
	// Claim the thread once, refusing a thread joining itself
	*failure = "unknown thread ID or thread already being joined";
	*reply = NULL;
	rl_mutex_lock(&ctx->mutex);
	wahe_native_thread_t *thread = ctx->native_threads;
	while (thread && (thread->thread_id != id || thread->creating || thread->joining))
		thread = thread->next;
	if (thread && thread == wahe_cur_native_thread)
	{
		*failure = "a thread cannot join itself";
		thread = NULL;
	}
	if (thread)
		thread->joining = 1;
	rl_mutex_unlock(&ctx->mutex);
	if (thread == NULL)
		return 0;

	// Wait without holding the module lock
	#ifdef _WIN32
	int joined = WaitForSingleObject(thread->thread_handle, INFINITE) == WAIT_OBJECT_0;
	if (joined)
		CloseHandle(thread->thread_handle);
	#else
	int joined = pthread_join(*(pthread_t *) thread->thread_handle, NULL) == 0;
	if (joined)
		free(thread->thread_handle);
	#endif
	if (!joined)
	{
		rl_mutex_lock(&ctx->mutex);
		thread->joining = 0;
		rl_mutex_unlock(&ctx->mutex);
		*failure = "OS thread join failed";
		return 0;
	}

	// Hand over the reply and release the record
	*reply = thread->reply;
	thread->reply = NULL;
	wahe_unlink_native_thread(ctx, thread);
	wahe_free_native_thread(thread);
	return 1;
}

static size_t wahe_native_thread_id(wahe_module_t *ctx)
{
	// The created thread running on this OS thread, 0 elsewhere
	return wahe_cur_native_thread && wahe_cur_native_thread->module == ctx ? wahe_cur_native_thread->thread_id : 0;
}

static void wahe_join_native_threads(wahe_module_t *ctx)
{
	// Refuse new threads, then ask the running ones to stop
	if (wahe_native_thread_id(ctx))
	{
		fprintf_rl(stderr, "Cannot shut down threads of module %s from one of its workers\n", ctx->module_name);
		return;
	}
	rl_mutex_lock(&ctx->mutex);
	ctx->native_threads_stopping = 1;
	int notify = ctx->native_threads != NULL;
	rl_mutex_unlock(&ctx->mutex);
	if (notify && ctx->dl_func[WAHE_FUNC_INPUT])
		wahe_send_input(ctx, "Stop threads");

	for (;;)
	{
		// Join each unclaimed thread, letting joins in progress finish
		size_t id = 0;
		int remaining;
		rl_mutex_lock(&ctx->mutex);
		remaining = ctx->native_threads != NULL;
		for (wahe_native_thread_t *t = ctx->native_threads; t; t = t->next)
			if (!t->creating && !t->joining)
				id = t->thread_id;
		rl_mutex_unlock(&ctx->mutex);
		if (!remaining)
			return;
		char *reply = NULL;
		const char *failure;
		if (id && wahe_join_native_thread(ctx, id, &reply, &failure))
			free(reply);
		else
		{
			#ifdef _WIN32
			Sleep(1);
			#else
			usleep(1000);
			#endif
		}
	}
}

void wahe_module_join_threads(wahe_module_t *ctx)
{
	// Native modules' threads are plain OS threads
	if (ctx && ctx->type == WAHE_MODULE_NATIVE)
	{
		wahe_join_native_threads(ctx);
		return;
	}

	// Translated modules manage their own workers whatever runtime the host has
	if (ctx && ctx->type == WAHE_MODULE_WASM_TO_NATIVE && ctx->wasm_decomp_runner)
	{
		wahe_join_translated_threads(ctx);
		return;
	}

	#ifdef WAHE_WASMTIME
	// Prevent new workers before waiting for all existing workers to finish cooperatively
	if (!ctx || ctx->type != WAHE_MODULE_WASMTIME)
		return;
	if (wahe_cur_wasmtime_runner && wahe_cur_wasmtime_runner->module == ctx && wahe_cur_wasmtime_runner->thread_id)
	{
		// Keep worker code from using the host shutdown path to wait on itself
		fprintf_rl(stderr, "Cannot shut down threads of module %s from one of its workers\n", ctx->module_name);
		return;
	}
	rl_mutex_lock(&ctx->mutex);
	ctx->threads_stopping = 1;
	int notify = 0;
	for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
		if (ctx->runner[i])
			notify = 1;
	notify = notify && ctx->runner[0]->func[WAHE_FUNC_INPUT].store_id != 0;
	rl_mutex_unlock(&ctx->mutex);

	// Let continuous workers receive a stop request before waiting for their exit
	if (notify)
		wahe_send_input(ctx, "Stop threads");

	for (;;)
	{
		// Snapshot an unclaimed worker while respecting concurrent joins
		size_t id = 0, remaining = 0;
		rl_mutex_lock(&ctx->mutex);
		for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
			if (ctx->runner[i])
			{
				remaining++;
				if (!ctx->runner[i]->creating && !ctx->runner[i]->joining)
					id = ctx->runner[i]->thread_id;
			}
		rl_mutex_unlock(&ctx->mutex);
		if (!remaining)
			return;
		if (id)
		{
			// Release each completed worker and discard its optional result during shutdown
			char *reply = NULL;
			const char *failure;
			if (wahe_join_module_thread(ctx, id, &reply, &failure))
				free(reply);
		}
		else
		{
			// Let in-flight joins finish without spinning on the module registry
			#ifdef _WIN32
			Sleep(1);
			#else
			usleep(1000);
			#endif
		}
	}
	#elif defined(WAHE_WAMR)
	// Prevent new WAMR workers before waiting for existing workers to finish
	if (!ctx || ctx->type != WAHE_MODULE_WAMR)
		return;
	if (wahe_cur_wamr_runner && wahe_cur_wamr_runner->module == ctx && wahe_cur_wamr_runner->thread_id)
	{
		// Keep worker code from waiting on itself during shutdown
		fprintf_rl(stderr, "Cannot shut down threads of module %s from one of its workers\n", ctx->module_name);
		return;
	}
	rl_mutex_lock(&ctx->mutex);
	ctx->threads_stopping = 1;
	int notify = 0;
	for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
		if (ctx->wamr_runner[i])
			notify = 1;
	notify = notify && ctx->wamr_runner[0]->func[WAHE_FUNC_INPUT] != NULL;
	rl_mutex_unlock(&ctx->mutex);

	// Let continuous workers receive a cooperative stop request
	if (notify)
		wahe_send_input(ctx, "Stop threads");

	for (;;)
	{
		// Snapshot an unclaimed WAMR worker while respecting concurrent joins
		size_t id = 0, remaining = 0;
		rl_mutex_lock(&ctx->mutex);
		for (size_t i = ctx->initial_runner_count; i < ctx->runner_count; i++)
			if (ctx->wamr_runner[i])
			{
				remaining++;
				if (!ctx->wamr_runner[i]->creating && !ctx->wamr_runner[i]->joining)
					id = ctx->wamr_runner[i]->thread_id;
			}
		rl_mutex_unlock(&ctx->mutex);
		if (!remaining)
			return;
		if (id)
		{
			// Release each completed worker and discard its optional shutdown reply
			char *reply = NULL;
			const char *failure;
			if (wahe_join_module_thread(ctx, id, &reply, &failure))
				free(reply);
		}
		else
		{
			// Let in-flight joins finish without spinning on the registry
			#ifdef _WIN32
			Sleep(1);
			#else
			usleep(1000);
			#endif
		}
	}
	#else
	(void) ctx;
	#endif
}
