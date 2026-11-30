#include <pq/vm.h>

static void vm_report(PQ_VM* vm, const char* fmt, ...)
{
	char what[2048];

	va_list args;

	va_start(args, fmt);
	vsnprintf(what, sizeof(what), fmt, args);
	va_end(args);

	vm->halt = true;
	vm->error(what);
}

#define VM_REPORT(...) vm_report(vm, __VA_ARGS__)

// stops the VM *and* leaves the current function, so a failed check never reaches the access it guards
#define VM_ERROR(...) \
	do \
	{ \
		VM_REPORT(__VA_ARGS__); \
		return; \
	} while (0)

//
// serialization
//

// once loading has failed, every read leaves `out` untouched (zero), so the rest of the load reads nothing
static void read_from_blob(PQ_VM* vm, const PQ_CompiledBlob* b, void* out, size_t type_size)
{
	if (vm->halt)
	{
		return;
	}

	if (vm->bp + type_size > b->size)
	{
		VM_ERROR("Unexpected end of program");
	}

	__builtin_memcpy(out, b->buffer + vm->bp, type_size);
	vm->bp += type_size;
}

// a count from the program, refused above `max` so it can never outgrow the tables sized for it
static uint16_t read_count(PQ_VM* vm, const PQ_CompiledBlob* b, uint16_t max)
{
	uint16_t n = 0;

	read_from_blob(vm, b, &n, sizeof(uint16_t));

	if (n > max)
	{
		VM_REPORT("Program has %d entries where at most %d fit", n, max);

		return 0;
	}

	return n;
}

// a zero-terminated string, which must end inside the program
static String read_string(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	if (vm->halt)
	{
		return (String){};
	}

	uint16_t start = vm->bp;

	while (vm->bp < b->size && b->buffer[vm->bp])
	{
		vm->bp++;
	}

	if (vm->bp >= b->size)
	{
		VM_REPORT("Unterminated string in program");

		return (String){};
	}

	return str_copy_c_str_from_to(vm->arena, (char*)b->buffer, start, vm->bp++);
}

// a byte read straight into a bool is undefined unless it is 0 or 1
static bool read_bool(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	uint8_t v = 0;

	read_from_blob(vm, b, &v, sizeof(uint8_t));

	return v != 0;
}

static void read_magic(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	uint32_t magic = 0;

	read_from_blob(vm, b, &magic, sizeof(uint32_t));

	if (magic != __builtin_bswap32('PIQR'))
	{
		VM_ERROR("Invalid magic");
	}
}

static void read_immediates(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	vm->immediate_count = read_count(vm, b, PQ_MAX_IMMEDIATES);

	vm->immediates = arena_push_array(vm->arena, PQ_Value, vm->immediate_count);

	for (uint16_t i = 0; i < vm->immediate_count; i++)
	{
		PQ_Value v = {};

		read_from_blob(vm, b, &v.type, sizeof(PQ_ValueType));

		switch (v.type)
		{
			case VALUE_NULL: break;
			
			case VALUE_NUMBER:  read_from_blob(vm, b, &v.n, sizeof(float)); break; 
			case VALUE_BOOLEAN: v.b = read_bool(vm, b); break;

			case VALUE_STRING:
			{
				v.s = read_string(vm, b);

				// string immediates keep their quotes, which pq_value_as_string() strips
				if (!vm->halt && v.s.length < 2)
				{
					VM_ERROR("Invalid string in program");
				}
			} break;

			default: VM_ERROR("Invalid value type");
		}

		vm->immediates[i] = v;
	}
}

static void read_procedures(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	vm->proc_info_count = read_count(vm, b, PQ_MAX_PROCEDURES);

	vm->proc_infos = arena_push_array(vm->arena, PQ_ProcedureInfo, vm->proc_info_count);

	for (uint16_t i = 0; i < vm->proc_info_count; i++)
	{
		PQ_ProcedureInfo pi = {};

		pi.foreign = read_bool(vm, b);
		read_from_blob(vm, b, &pi.local_count, sizeof(uint16_t));
		read_from_blob(vm, b, &pi.arg_count, sizeof(uint16_t));
		read_from_blob(vm, b, &pi.first_inst, sizeof(uint16_t));

		if (pi.foreign)
		{
			pi.foreign_name = read_string(vm, b);
		}
		
		vm->proc_infos[i] = pi;
	}
}

static void read_global_count(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	vm->global_count = read_count(vm, b, PQ_MAX_GLOBALS);

	vm->globals = arena_push_array(vm->arena, PQ_Value, vm->global_count);

	for (uint16_t i = 0; i < vm->global_count; i++)
	{
		vm->globals[i] = pq_value_null();
	}
}

static void read_local_count(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	vm->local_count = read_count(vm, b, PQ_MAX_LOCALS);

	for (uint16_t i = 0; i < vm->local_count; i++)
	{
		vm->locals[i] = pq_value_null();
	}
}

static void read_instructions(PQ_VM* vm, const PQ_CompiledBlob* b)
{
	vm->instruction_count = read_count(vm, b, PQ_MAX_INSTRUCTIONS);

	vm->instructions = arena_push_array(vm->arena, PQ_Instruction, vm->instruction_count);

	for (uint16_t i = 0; i < vm->instruction_count; i++)
	{
		PQ_Instruction it = {};

		read_from_blob(vm, b, &it.type, sizeof(PQ_InstructionType));

		if (pq_inst_needs_arg(it.type))
		{
			read_from_blob(vm, b, &it.arg, sizeof(uint16_t));
		}
	
		vm->instructions[i] = it;
	}
}

static void read_blob(PQ_VM* vm, const PQ_CompiledBlob* b)
{	
	read_magic(vm, b);
	read_immediates(vm, b);
	read_procedures(vm, b);
	read_global_count(vm, b);
	read_local_count(vm, b);
	read_instructions(vm, b);
}

//
// instructions
//

#define VERIFY_STACK_OVERFLOW() \
	if (vm->stack_size >= PQ_MAX_STACK_SIZE) \
	{ \
		VM_ERROR("Stack overflow"); \
	}

// a call may only pop what it pushed itself: below its stack_base are its caller's values, and taking one
// lets it leave its own array in the caller's slot, which then dangles once RETURN frees that array
static uint16_t stack_floor(PQ_VM* vm)
{
	return vm->call_frame_count > 0 ? vm->call_frames[vm->call_frame_count - 1].stack_base : 0;
}

#define VERIFY_STACK_UNDERFLOW() \
	if (vm->stack_size <= stack_floor(vm)) \
	{ \
		VM_ERROR("Stack underflow"); \
	}

// 32 bits so base + idx cannot wrap around into a caller's locals; callers check it against local_count,
// which keeps a procedure to its own locals and never lets it see a stale value from an earlier call
static uint32_t get_local_idx(PQ_VM* vm, uint16_t idx)
{
	if (vm->call_frame_count > 0)
	{
		const PQ_CallFrame* cf = &vm->call_frames[vm->call_frame_count - 1];

		return (uint32_t)cf->local_base + idx;
	}

	return idx;
}

// An array is freed when the call that made it returns (its depth is that call's frame count). Storing it
// somewhere that lives longer would leave a dangling array behind, so only stores into a place made at the
// same depth or deeper are allowed. Globals live forever: depth 0.
static bool outlives(PQ_Value v, uint16_t depth)
{
	return v.type != VALUE_ARRAY || v.a.depth <= depth;
}

static void CALL(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->proc_info_count)
	{
		VM_ERROR("Callee index %d out of bounds.\nProcedure count: %d", idx, vm->proc_info_count);
	}

	const PQ_ProcedureInfo* pi = &vm->proc_infos[idx];

	if (vm->call_frame_count >= PQ_MAX_CALL_FRAMES)
	{
		VM_ERROR("Call frame overflow");
	}

	// arg_count and local_count come from the program, so check everything this call adds up front
	if (vm->local_count + pi->arg_count + (pi->foreign ? 0 : pi->local_count) > PQ_MAX_LOCALS)
	{
		VM_ERROR("Local overflow");
	}

	if (pi->arg_count > vm->stack_size - stack_floor(vm))
	{
		VM_ERROR("Stack underflow");
	}

	PQ_CallFrame* cf = &vm->call_frames[vm->call_frame_count++];

	cf->return_ip = vm->ip + 1;
	cf->local_base = vm->local_count;

	// set before the arguments are popped, so the checks below already see this call's floor
	cf->stack_base = vm->stack_size - pi->arg_count;

	cf->scratch = scratch_make(vm->arena);

	vm->local_count += pi->arg_count;

	// for convenience, we pop the arguments off the stack in reversed order
	for (uint16_t i = 0; i < pi->arg_count; i++) 
	{
		VERIFY_STACK_UNDERFLOW();

		vm->locals[(vm->local_count - 1) - i] = vm->stack[--vm->stack_size];
	}
	
	if (!pi->foreign)
	{
		// push locals found in procedure
		for (uint16_t i = 0; i < pi->local_count; i++) 
		{
			if (vm->local_count >= PQ_MAX_LOCALS)
			{
				VM_ERROR("Local overflow");
			}

			vm->locals[vm->local_count++] = pq_value_null();
		}
		
		vm->ip = pi->first_inst;
	}
	// foreign procedures use a different calling "convention".
	//
	// instead of relying on a pregenerated return call, 
	// they call their function pointer, clean up the call frame
	// and move on
	else
	{
		if (!pi->proc)
		{
			VM_ERROR("Undefined foreign procedure '%.*s'", s_fmt(pi->foreign_name));
		}

		pi->proc(vm);

		if (vm->halt)
		{
			return;
		}

		VERIFY_STACK_UNDERFLOW();

		PQ_Value ret = vm->stack[--vm->stack_size];

		if (vm->call_frame_count <= 0)
		{
			VM_ERROR("Call frame underflow");
		}

		PQ_CallFrame cf = vm->call_frames[--vm->call_frame_count];

		vm->stack_size = cf.stack_base;
		vm->local_count = cf.local_base;

		if (ret.type == VALUE_ARRAY)
		{
			VM_ERROR("Invalid array return");
		}

		if (ret.type != VALUE_NULL)
		{
			VERIFY_STACK_OVERFLOW();

			vm->stack[vm->stack_size++] = ret;
		}
		
		scratch_release(cf.scratch);

		vm->ip++;
	}
}

static void LOAD_IMMEDIATE(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->immediate_count)
	{
		VM_ERROR("Immediate index out of bounds");
	}

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = vm->immediates[idx];

	vm->ip++;
}

// the element `idx_v` selects in `array`, or nullptr after reporting an error
static PQ_Value* element(PQ_VM* vm, PQ_Value* array, PQ_Value idx_v)
{
	if (array->type != VALUE_ARRAY)
	{
		VM_REPORT("Subscript of a value that is not an array");

		return nullptr;
	}

	if (!pq_value_can_be_number(idx_v))
	{
		VM_REPORT("Invalid array subscript");

		return nullptr;
	}

	float f = pq_value_as_number(idx_v);

	// null is NaN, which indexed element 0 before these checks; keep that
	if (f != f)
	{
		f = 0.0f;
	}

	// compared as a float: converting an out-of-range float to an int is undefined
	if (!(f > -1.0f && f < array->a.count))
	{
		VM_REPORT("Array index out of bounds");

		return nullptr;
	}

	return &array->a.elements[(uint16_t)f];
}

static void LOAD_LOCAL(PQ_VM* vm, uint16_t idx)
{
	uint32_t i = get_local_idx(vm, idx);

	if (i >= vm->local_count)
	{
		VM_ERROR("Local index out of bounds");
	}

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = vm->locals[i];

	vm->ip++;
}

static void STORE_LOCAL(PQ_VM* vm, uint16_t idx)
{
	uint32_t i = get_local_idx(vm, idx);

	if (i >= vm->local_count)
	{
		VM_ERROR("Local index out of bounds");
	}

	VERIFY_STACK_UNDERFLOW();

	// no lifetime check: a local dies with its call, and every array still alive is from this call or an outer one
	vm->locals[i] = vm->stack[--vm->stack_size];

	vm->ip++;
}

static void LOAD_GLOBAL(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->global_count)
	{	
		VM_ERROR("Global index out of bounds");
	}

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = vm->globals[idx];

	vm->ip++;
}

static void STORE_GLOBAL(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->global_count)
	{
		VM_ERROR("Global index out of bounds");
	}

	VERIFY_STACK_UNDERFLOW();

	if (!outlives(vm->stack[vm->stack_size - 1], 0))
	{
		VM_ERROR("An array made inside a procedure cannot be kept in a global");
	}

	vm->globals[idx] = vm->stack[--vm->stack_size];

	vm->ip++;
}

static void load_subscript(PQ_VM* vm, PQ_Value* array)
{
	VERIFY_STACK_UNDERFLOW();

	PQ_Value* e = element(vm, array, vm->stack[--vm->stack_size]);

	if (!e)
	{
		return;
	}

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = *e;

	vm->ip++;
}

static void store_subscript(PQ_VM* vm, PQ_Value* array)
{
	VERIFY_STACK_UNDERFLOW();

	PQ_Value idx_v = vm->stack[--vm->stack_size];

	VERIFY_STACK_UNDERFLOW();

	PQ_Value v = vm->stack[--vm->stack_size];

	PQ_Value* e = element(vm, array, idx_v);

	if (!e)
	{
		return;
	}

	if (!outlives(v, array->a.depth))
	{
		VM_ERROR("An array cannot be kept in an array that lives longer");
	}

	*e = v;

	vm->ip++;
}

static void LOAD_LOCAL_SUBSCRIPT(PQ_VM* vm, uint16_t idx)
{
	uint32_t i = get_local_idx(vm, idx);

	if (i >= vm->local_count)
	{
		VM_ERROR("Local index out of bounds");
	}

	load_subscript(vm, &vm->locals[i]);
}

static void STORE_LOCAL_SUBSCRIPT(PQ_VM* vm, uint16_t idx)
{
	uint32_t i = get_local_idx(vm, idx);

	if (i >= vm->local_count)
	{
		VM_ERROR("Local index out of bounds");
	}

	store_subscript(vm, &vm->locals[i]);
}

static void LOAD_GLOBAL_SUBSCRIPT(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->global_count)
	{
		VM_ERROR("Global index out of bounds");
	}

	load_subscript(vm, &vm->globals[idx]);
}

static void STORE_GLOBAL_SUBSCRIPT(PQ_VM* vm, uint16_t idx)
{
	if (idx >= vm->global_count)
	{
		VM_ERROR("Global index out of bounds");
	}

	store_subscript(vm, &vm->globals[idx]);
}

static void JUMP(PQ_VM* vm, uint16_t to)
{
	if (to >= vm->instruction_count)
	{
		VM_ERROR("Instruction pointer out of bounds");
	}

	vm->ip = to;
}

static void JUMP_COND(PQ_VM* vm, uint16_t to)
{
	if (to >= vm->instruction_count)
	{
		VM_ERROR("Jump target out of bounds");
	}

	VERIFY_STACK_UNDERFLOW();

	vm->ip = pq_value_as_boolean(vm->stack[--vm->stack_size]) ? to : vm->ip + 1;
}

static void LOAD_NULL(PQ_VM* vm)
{
	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = pq_value_null();

	vm->ip++;
}

// TODO: arrays are the only values that get allocated dynamically at runtime. 
//       they get cleaned up upon leaving a call frame, however, scopes don't 
//       do this at the moment.
static void LOAD_ARRAY(PQ_VM* vm, uint16_t size)
{
	// leaves room for alignment and for the temporary strings print() and text() make afterwards
	if (vm->arena->offset + alignof(PQ_Value) + size * sizeof(PQ_Value) + PQ_MAX_BLOB_SIZE >= vm->arena->capacity)
	{
		VM_ERROR("Out of memory");
	}

	PQ_Value array = pq_value_array(vm->arena, size);

	array.a.depth = vm->call_frame_count;
	
	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = array;

	vm->ip++;
}

// these ones are very repetative
#define DEFINE_OPS \
	OP(ADD, add) \
	OP(SUB, sub) \
	OP(DIV, div) \
	OP(MUL, mul) \
	OP(MOD, mod) \
	OP(AND, and) \
	OP(OR, or) \
	OP(GREATER_THAN, gt) \
	OP(LESS_THAN, lt) \
	OP(EQUALS, equals) \
	OP(GREATER, greater) \
	OP(LESS, less) \
	OP(BW_OR, bw_or) \
	OP(BW_AND, bw_and) \
	OP(BW_XOR, bw_xor) \
	OP(BW_LEFT_SHIFT, bw_left_shift) \
	OP(BW_RIGHT_SHIFT, bw_right_shift) \

#define OP(name, op) \
	static void name(PQ_VM* vm) \
	{ \
		VERIFY_STACK_UNDERFLOW(); \
		\
		PQ_Value r = vm->stack[--vm->stack_size]; \
		\
		VERIFY_STACK_UNDERFLOW(); \
		\
		PQ_Value l = vm->stack[--vm->stack_size]; \
		\
		VERIFY_STACK_OVERFLOW(); \
		\
		vm->stack[vm->stack_size++] = pq_value_##op(l, r); \
		\
		vm->ip++; \
		\
	}

DEFINE_OPS

static void NOT(PQ_VM* vm)
{
	VERIFY_STACK_UNDERFLOW();

	PQ_Value l = vm->stack[--vm->stack_size];

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = pq_value_not(l);

	vm->ip++;
}

static void NEGATE(PQ_VM* vm)
{
	VERIFY_STACK_UNDERFLOW();

	PQ_Value l = vm->stack[--vm->stack_size];

	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = pq_value_mul(l, pq_value_number(-1.0f));

	vm->ip++;
}

static void RETURN(PQ_VM* vm)
{
	VERIFY_STACK_UNDERFLOW();

	PQ_Value ret = vm->stack[--vm->stack_size];

	if (vm->call_frame_count <= 0)
	{
		VM_ERROR("Call frame underflow");
	}

	PQ_CallFrame cf = vm->call_frames[--vm->call_frame_count];	

	vm->stack_size = cf.stack_base;
	vm->local_count = cf.local_base;

	if (ret.type == VALUE_ARRAY)
	{
		VM_ERROR("Invalid array return");
	}
	
	if (ret.type != VALUE_NULL)
	{
		VERIFY_STACK_OVERFLOW();

		vm->stack[vm->stack_size++] = ret;
	}

	scratch_release(cf.scratch);

	vm->ip = cf.return_ip;
}

static void HALT(PQ_VM* vm)
{
	vm->stack_size = 0;
	vm->local_count = 0;
	vm->call_frame_count = 0;

	vm->halt = true;
}

void pq_vm_init(PQ_VM* vm, Arena* arena, const PQ_CompiledBlob* b, PQ_VMErrorFn error)
{
	// zero counts even if loading stops early, so nothing that runs afterwards walks a half-made table
	*vm = (PQ_VM){};

	vm->arena = arena;

	vm->error = error;

	if (b->size > PQ_MAX_BLOB_SIZE)
	{
		VM_ERROR("Provided blob is too big");
	}

	vm->call_frames = arena_push_array(arena, PQ_CallFrame, PQ_MAX_CALL_FRAMES);
	vm->stack = arena_push_array(arena, PQ_Value, PQ_MAX_STACK_SIZE);
	vm->locals = arena_push_array(arena, PQ_Value, PQ_MAX_LOCALS);

	vm->bp = 0;

	// a load error leaves halt set, so a refused program never runs
	read_blob(vm, b);
}

bool pq_execute(PQ_VM* vm)
{
	if (vm->halt)
	{
		return false;
	}

	if (vm->ip >= vm->instruction_count)
	{
		VM_REPORT("Instruction pointer out of bounds");

		return false;
	}

	PQ_Instruction it = vm->instructions[vm->ip];

	switch (it.type)
	{
		case INST_CALL:                   CALL(vm, it.arg); break;
		case INST_LOAD_IMMEDIATE:         LOAD_IMMEDIATE(vm, it.arg); break;
		case INST_LOAD_LOCAL:             LOAD_LOCAL(vm, it.arg); break;
		case INST_STORE_LOCAL:            STORE_LOCAL(vm, it.arg); break;
		case INST_LOAD_GLOBAL:            LOAD_GLOBAL(vm, it.arg); break;
		case INST_STORE_GLOBAL:           STORE_GLOBAL(vm, it.arg); break;
		case INST_LOAD_LOCAL_SUBSCRIPT:   LOAD_LOCAL_SUBSCRIPT(vm, it.arg); break;
		case INST_STORE_LOCAL_SUBSCRIPT:  STORE_LOCAL_SUBSCRIPT(vm, it.arg); break;
		case INST_LOAD_GLOBAL_SUBSCRIPT:  LOAD_GLOBAL_SUBSCRIPT(vm, it.arg); break;
		case INST_STORE_GLOBAL_SUBSCRIPT: STORE_GLOBAL_SUBSCRIPT(vm, it.arg); break;
		case INST_LOAD_ARRAY:             LOAD_ARRAY(vm, it.arg); break;
		case INST_JUMP:                   JUMP(vm, it.arg); break;
		case INST_JUMP_COND:              JUMP_COND(vm, it.arg); break;
		case INST_LOAD_NULL:              LOAD_NULL(vm); break;
		case INST_ADD:                    ADD(vm); break;
		case INST_SUB:                    SUB(vm); break;
		case INST_DIV:                    DIV(vm); break;
		case INST_MUL:                    MUL(vm); break;
		case INST_MOD:                    MOD(vm); break;
		case INST_AND:                    AND(vm); break;
		case INST_OR:                     OR(vm); break;
		case INST_GREATER_THAN:           GREATER_THAN(vm); break;
		case INST_LESS_THAN:              LESS_THAN(vm); break;
		case INST_EQUALS:                 EQUALS(vm); break;
		case INST_GREATER:                GREATER(vm); break;
		case INST_LESS:                   LESS(vm); break;
		case INST_NOT:                    NOT(vm); break;
		case INST_NEGATE:                 NEGATE(vm); break;
		case INST_BW_OR:                  BW_OR(vm); break;
		case INST_BW_AND:                 BW_AND(vm); break;
		case INST_BW_XOR:                 BW_XOR(vm); break;
		case INST_BW_LEFT_SHIFT:          BW_LEFT_SHIFT(vm); break;
		case INST_BW_RIGHT_SHIFT:         BW_RIGHT_SHIFT(vm); break;
		case INST_RETURN:                 RETURN(vm); break;
		case INST_HALT:                   HALT(vm); break;

		default: VM_REPORT("Illegal instruction %d", it.type); break;
	}

	return !vm->halt;
}

// the helpers below are for native procedures: a program that declares a native with the wrong
// argument count must not let it read or write outside the VM's tables

PQ_Value pq_vm_get_local(PQ_VM* vm, uint16_t idx)
{
	uint32_t i = get_local_idx(vm, idx);

	if (i >= vm->local_count)
	{
		VM_REPORT("Local index out of bounds");

		return pq_value_null();
	}

	return vm->locals[i];
}

PQ_Value pq_vm_pop(PQ_VM* vm)
{
	if (vm->stack_size <= stack_floor(vm))
	{
		VM_REPORT("Stack underflow");

		return pq_value_null();
	}

	return vm->stack[--vm->stack_size];
}

void pq_vm_push(PQ_VM* vm, PQ_Value v)
{
	VERIFY_STACK_OVERFLOW();

	vm->stack[vm->stack_size++] = v;
}

void pq_vm_bind_foreign_proc(PQ_VM* vm, String name, PQ_NativeProcedure proc)
{
	for (uint16_t i = 0; i < vm->proc_info_count; i++)
	{
		PQ_ProcedureInfo* pi = &vm->proc_infos[i];

		if (str_equals(name, pi->foreign_name))
		{
			pi->proc = proc;
		}
	}
}