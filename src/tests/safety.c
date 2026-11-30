// Safety tests for piqro's compiler and VM. A broken or hostile program (a damaged or hand-made QR
// code, an array index out of range, a program too big for one QR code) must stop with an error and
// never read or write memory outside what the VM gave it.
//
// Build with AddressSanitizer, so any bad memory access crashes the test instead of passing quietly
// (Linux or WSL; clang 19+ or gcc 13+):
//   clang -std=c23 -Isrc -g -O1 -fsanitize=address,undefined src/tests/safety.c -o bin/safety -lm
//   gcc -std=c2x -Dconstexpr=const -Isrc -g -O1 -fsanitize=address,undefined src/tests/safety.c -o bin/safety -lm
//   ASAN_OPTIONS=detect_leaks=0 bin/safety src/cli/test_bed.pq [more.pq ...]
// Each extra .pq file must compile and run 300,000 steps without an error (with every test() passing),
// then thousands of damaged copies of it are run too.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined __clang__
	// clang builtins piqro uses, for gcc
	#define __builtin_align_up(x, a) ((((x) + (a) - 1) / (a)) * (a))
	#define __builtin_elementwise_min(a, b) ((a) < (b) ? (a) : (b))
	#define __builtin_elementwise_max(a, b) ((a) > (b) ? (a) : (b))
#endif

#include <base/arena.h>

// Every arena allocation gets its own heap block, so AddressSanitizer catches an overflow from one
// VM table into the next (in one shared buffer it would go unnoticed). The arena's offset and
// capacity still count, so "out of memory" behaves as before. Blocks are freed by free_blocks().
typedef struct
{
	void* ptr;
	Arena* arena;
	size_t offset;
} Block;

static Block blocks[1 << 16];
static uint32_t block_count;

static void* test_arena_push(Arena* arena, size_t size, size_t align)
{
	size_t offset = __builtin_align_up(arena->offset, align);

	ASSERT(offset < arena->capacity && size < arena->capacity - offset);
	ASSERT(block_count < COUNT_OF(blocks));

	arena->offset = offset + size;

	void* ptr = calloc(1, size ? size : 1);

	blocks[block_count++] = (Block){ ptr, arena, offset };

	return ptr;
}

// A scratch release frees what it gives back, so AddressSanitizer reports any later use of it, such as
// an array that outlived the call that made it. (In the real arena that memory is silently reused.)
static void test_scratch_release(Scratch scratch)
{
	for (uint32_t i = block_count; i-- > 0;)
	{
		if (blocks[i].ptr && blocks[i].arena == scratch.arena && blocks[i].offset >= scratch.offset)
		{
			free(blocks[i].ptr);
			blocks[i].ptr = nullptr;
		}
	}

	while (block_count && !blocks[block_count - 1].ptr)
	{
		block_count--;
	}

	scratch.arena->offset = scratch.offset;
}

static void free_blocks()
{
	while (block_count)
	{
		free(blocks[--block_count].ptr);
	}
}

#define _arena_push test_arena_push
#define scratch_release test_scratch_release

#include <pq/compiler.h>
#include <pq/vm.h>
#include <runtime/canvas.h>
#include <runtime/state.h>

static bool had_error;
static char last_error[256];

static void compiler_error_fn(uint16_t line, const char* what)
{
	if (!had_error)
	{
		snprintf(last_error, sizeof(last_error), "line %d: %s", line, what);
	}

	had_error = true;
}

static void vm_error_fn(const char* what)
{
	if (!had_error)
	{
		snprintf(last_error, sizeof(last_error), "%s", what);
	}

	had_error = true;
}

void rt_print(const char* text)
{
	(void)text;
}

// the sizes the browser build uses (src/web/main.c)
static uint8_t compiler_mem[4 * 1024 * 1024];
static uint8_t rt_mem[256 * 1024];
static Arena compiler_arena;
static Arena rt_arena;
static RT_State rt;
static PQ_VM vm;

// test(condition, name), as in the CLI, so piqro's own src/cli/test_bed.pq can run here
static int lang_passed, lang_failed;

static void test_proc(PQ_VM* vm)
{
	if (pq_value_as_boolean(pq_vm_get_local(vm, 0)))
	{
		lang_passed++;
	}
	else
	{
		lang_failed++;
	}

	pq_vm_return(vm);
}

// compile `source`; the blob is copied into its own exactly-sized heap block
static PQ_CompiledBlob compile(const char* source)
{
	free_blocks();
	had_error = false;
	compiler_arena = arena_make(compiler_mem, sizeof(compiler_mem));
	rt_arena = arena_make(rt_mem, sizeof(rt_mem));

	rt = (RT_State){};
	rt_state_init(&rt_arena, &rt);

	PQ_Compiler c = {};
	pq_compiler_init(&c, &compiler_arena, (String){ (char*)source, strlen(source) }, compiler_error_fn);
	rt_declare_procedures(&c);
	pq_compiler_declare_foreign_proc(&c, s("test"), 2);

	PQ_CompiledBlob b = pq_compile(&c);

	PQ_CompiledBlob copy = { malloc(b.size ? b.size : 1), b.size };

	if (b.size)
	{
		memcpy(copy.buffer, b.buffer, b.size);
	}

	return copy;
}

// load and run a blob for at most `steps` instructions; true if it stopped with an error
static bool run(PQ_CompiledBlob b, uint32_t steps)
{
	free_blocks();
	had_error = false;
	rt_arena = arena_make(rt_mem, sizeof(rt_mem));

	rt = (RT_State){};
	rt_state_init(&rt_arena, &rt);

	vm = (PQ_VM){};
	pq_vm_init(&vm, &rt_arena, &b, vm_error_fn);

	// bound even after a failed load, as the browser does
	rt_bind_procedures(&vm);
	pq_vm_bind_foreign_proc(&vm, s("test"), test_proc);

	for (uint32_t i = 0; i < steps && !had_error && pq_execute(&vm); i++)
	{
		// a held key now and then, so input paths run too
		rt.a_key = (i / 64) & 1;
		rt.left_key = (i / 96) & 1;
	}

	return had_error;
}

static int failures;

static void check(bool ok, const char* name)
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", name, had_error ? " -> " : "", had_error ? last_error : "");

	if (!ok)
	{
		failures++;
	}
}

// a blob made by hand: magic, then the given bytes
static PQ_CompiledBlob hand_made(const uint8_t* bytes, size_t n)
{
	PQ_CompiledBlob b = { malloc(4 + n), (uint16_t)(4 + n) };

	memcpy(b.buffer, "PIQR", 4);
	memcpy(b.buffer + 4, bytes, n);

	return b;
}

static uint32_t rng = 12345;

static uint32_t next_random()
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;

	return rng;
}

// run every truncation and many corruptions of a program; the sanitizer fails the test on a bad access
static void corrupt(const char* name, PQ_CompiledBlob good)
{
	uint32_t runs = 0;

	for (uint16_t n = 0; n < good.size; n++)
	{
		PQ_CompiledBlob b = { malloc(n ? n : 1), n };
		memcpy(b.buffer, good.buffer, n);
		run(b, 2000);
		free(b.buffer);
		runs++;
	}

	PQ_CompiledBlob b = { malloc(good.size), good.size };

	for (uint16_t i = 0; i < good.size; i++)
	{
		const uint8_t was = good.buffer[i];
		const uint8_t tries[] = { 0x00, 0xff, 0x7f, 0x80, was ^ 0x01, (uint8_t)(was + 1) };

		for (size_t t = 0; t < COUNT_OF(tries); t++)
		{
			memcpy(b.buffer, good.buffer, good.size);
			b.buffer[i] = tries[t];
			run(b, 2000);
			runs++;
		}
	}

	for (uint32_t r = 0; r < 3000; r++)
	{
		memcpy(b.buffer, good.buffer, good.size);

		for (uint32_t k = 1 + next_random() % 8; k > 0; k--)
		{
			b.buffer[next_random() % good.size] = (uint8_t)next_random();
		}

		run(b, 2000);
		runs++;
	}

	free(b.buffer);

	had_error = false;
	printf("ok   %s: %u damaged copies ran without a bad memory access\n", name, runs);
}

static char* read_file(const char* path)
{
	FILE* f = fopen(path, "rb");

	if (!f)
	{
		return nullptr;
	}

	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);

	char* s = calloc(1, n + 1);
	fread(s, 1, n, f);
	fclose(f);

	return s;
}

int main(int argc, char** argv)
{
	// unbuffered, so the results so far still show if a bad access kills the test
	setvbuf(stdout, nullptr, _IONBF, 0);

	// --- programs that break the rules while running ---

	{
		PQ_CompiledBlob b = compile("var A[2]\nvar B[2]\nB[0] = 7\nA[2] = 9\n");
		bool stopped = run(b, 1000);
		PQ_Value v = vm.globals[1].a.elements[0];
		check(stopped && v.n == 7, "writing past an array stops before the write (global)");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("var A[2]\nvar B[2]\nB[1] = 7\nB[0 - 1] = 9\n");
		bool stopped = run(b, 1000);
		check(stopped && vm.globals[0].a.elements[1].n != 9, "writing before an array stops before the write");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f()\n{\n\tvar A[2]\n\tvar B[2]\n\tB[0] = 7\n\tA[2] = 9\n\treturn B[0]\n}\nvar r = f()\n");
		check(run(b, 1000), "writing past an array stops (local)");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("var A[2]\nvar x = A[5]\n");
		check(run(b, 1000), "reading past an array stops");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f(n)\n{\n\treturn f(n + 1)\n}\nvar r = f(0)\n");
		check(run(b, 100000), "endless recursion stops");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f(a, b)\n{\n\treturn f(a, b)\n}\nvar r = f(1, 2)\n");
		check(run(b, 100000), "endless recursion with arguments stops");
		free(b.buffer);
	}

	{
		// the array is freed when f returns; g would point at freed memory that later arrays reuse
		PQ_CompiledBlob b = compile("var g\ndefine f()\n{\n\tvar A[3]\n\tg = A\n\treturn 0\n}\nvar r = f()\n");
		check(run(b, 1000), "an array made in a procedure cannot be kept in a global");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f(X)\n{\n\tvar B[2]\n\tX[0] = B\n\treturn 0\n}\nvar A[2]\nvar r = f(A)\n");
		check(run(b, 1000), "an array made in a procedure cannot be kept in an older array");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f(X)\n{\n\tX[1] = 5\n\treturn 0\n}\nvar A[2]\nvar r = f(A)\nvar G[2]\nvar H = G\nH[0] = 3\n");
		bool stopped = run(b, 1000);
		check(!stopped && vm.globals[0].a.elements[1].n == 5 && vm.globals[2].a.elements[0].n == 3,
			"arrays can still be filled in procedures and shared between globals");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("define f()\n{\n\tvar s = 'abc'\n\treturn s[1]\n}\nvar r = f()\n");
		check(run(b, 1000), "subscripting a string stops");
		free(b.buffer);
	}

	{
		// g() returns nothing, so `var y = g()` in f would pop the caller's `k` and f's array would take its
		// place on the stack, surviving the return after its memory is freed
		PQ_CompiledBlob b = compile("define g()\n{\n}\ndefine f()\n{\n\tvar t[4]\n\tvar y = g()\n\tt\n}\n"
			"{\n\tvar k\n\tk\n\tk = f()\n\tprint('xxxxxxxxxxxxxxxxxxxxxxxx')\n\tvar q = k[0]\n}\n");
		check(!had_error && run(b, 1000), "a procedure cannot pop its caller's values");
		free(b.buffer);
	}

	{
		static char longp[4096];
		strcpy(longp, "print('");
		for (int i = 0; i < 2000; i++) strcat(longp, "x");
		strcat(longp, "')\n");
		PQ_CompiledBlob b = compile(longp);
		check(!had_error && !run(b, 100), "printing a 2000-character string is safe");
		free(b.buffer);
	}

	{
		// each of these used to loop forever or read outside the font
		PQ_CompiledBlob b = compile("text(0, 0, 1, '\xc3\xa9')\nfill_rect(30000, 0, 5000, 1)\nline(0 - 30000, 0 - 30000, 30000, 30000)\n"
			"rect(30000, 30000, 5000, 5000)\nfill_circle(100, 100, 30000)\n");
		check(!had_error && !run(b, 100), "extreme drawing calls finish");
		free(b.buffer);
	}

	// --- programs the compiler must refuse ---

	{
		// about 5,000 bytes of bytecode, well over one QR code
		static char big[64 * 1024];
		strcpy(big, "var x = 0\n");
		for (int i = 0; i < 1000; i++) strcat(big, "x += 1\n");
		PQ_CompiledBlob b = compile(big);
		check(had_error, "a program over 2953 bytes is a compile error");
		free(b.buffer);
	}

	{
		static char many[256 * 1024];
		strcpy(many, "var x = 0\n");
		for (int i = 0; i < 3000; i++) strcat(many, "x = x\n");
		PQ_CompiledBlob b = compile(many);
		check(had_error, "too many tokens is a compile error");
		free(b.buffer);
	}

	{
		static char vars[64 * 1024];
		vars[0] = 0;
		for (int i = 0; i < 600; i++) sprintf(vars + strlen(vars), "var v%d = 0\n", i);
		PQ_CompiledBlob b = compile(vars);
		check(had_error, "too many variables is a compile error");
		free(b.buffer);
	}

	{
		static char nums[64 * 1024];
		strcpy(nums, "var x = 0\n");
		for (int i = 0; i < 300; i++) sprintf(nums + strlen(nums), "x = %d\n", i + 1000);
		PQ_CompiledBlob b = compile(nums);
		check(had_error, "too many constants is a compile error");
		free(b.buffer);
	}

	{
		// block-scoped top-level variables add up: the VM keeps all of them at once
		static char blocks_src[64 * 1024];
		blocks_src[0] = 0;
		for (int i = 0; i < 520; i++) sprintf(blocks_src + strlen(blocks_src), "if true{var v%d}\n", i);
		PQ_CompiledBlob b = compile(blocks_src);
		check(had_error, "too many top-level block variables is a compile error");
		free(b.buffer);
	}

	{
		// broken source that used to make the compiler spin forever or read past the source
		const char* broken[] = { ")", "else\n", "forever {\n", "print(", "@", "'abc", "var x = (1 + \n", "if true\n{\n" };

		for (size_t i = 0; i < COUNT_OF(broken); i++)
		{
			PQ_CompiledBlob b = compile(broken[i]);
			char name[64];
			snprintf(name, sizeof(name), "broken source %zu is a compile error", i);
			check(had_error, name);
			free(b.buffer);
		}
	}

	{
		// each level parses the inner subscript twice: 2^22 steps, which used to fill the compiler's arena
		static char nested[1024];
		strcpy(nested, "var a[2]\n");
		for (int i = 0; i < 22; i++) strcat(nested, "a[");
		strcat(nested, "0");
		for (int i = 0; i < 22; i++) strcat(nested, "]=1");
		strcat(nested, "\n");
		PQ_CompiledBlob b = compile(nested);
		check(had_error, "exponentially nested element assignments are a compile error");
		free(b.buffer);
	}

	{
		static char deep[4096];
		strcpy(deep, "var x = ");
		for (int i = 0; i < 1000; i++) strcat(deep, "(");
		strcat(deep, "1");
		for (int i = 0; i < 1000; i++) strcat(deep, ")");
		strcat(deep, "\n");
		PQ_CompiledBlob b = compile(deep);
		check(had_error, "1000 nested brackets are a compile error, not a stack overflow");
		free(b.buffer);
	}

	{
		// ordinary deep code still compiles: a 50-term sum and 40 nested brackets
		static char sum[4096];
		strcpy(sum, "var x = 1");
		for (int i = 0; i < 49; i++) strcat(sum, " + 1");
		strcat(sum, "\nvar y = ");
		for (int i = 0; i < 40; i++) strcat(sum, "(");
		strcat(sum, "2");
		for (int i = 0; i < 40; i++) strcat(sum, ")");
		strcat(sum, "\n");
		PQ_CompiledBlob b = compile(sum);
		check(!had_error && !run(b, 1000) && vm.globals[0].n == 50 && vm.globals[1].n == 2, "a 50-term sum and 40 nested brackets still work");
		free(b.buffer);
	}

	{
		PQ_CompiledBlob b = compile("print('\\q')\n");
		check(had_error, "an unknown escape sequence is a compile error");
		free(b.buffer);
	}

	// --- hand-made programs, as a hostile QR code could carry ---

	{
		PQ_CompiledBlob b = { calloc(1, 5000), 5000 };
		memcpy(b.buffer, "PIQR", 4);
		check(run(b, 100), "a program bigger than one QR code is refused");
		free(b.buffer);
	}

	{
		// no immediates, no procedures, no globals, 60000 locals
		const uint8_t bytes[] = { 0, 0, 0, 0, 0, 0, 0x60, 0xea, 0, 0 };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a huge local count is refused");
		free(b.buffer);
	}

	{
		// one string immediate with no end
		const uint8_t bytes[] = { 1, 0, VALUE_STRING, 'a', 'b', 'c' };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a string with no end is refused");
		free(b.buffer);
	}

	{
		// 65535 immediates in a 10-byte program
		const uint8_t bytes[] = { 0xff, 0xff, VALUE_NUMBER, 0, 0, 0, 0 };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "more immediates than the program holds is refused");
		free(b.buffer);
	}

	{
		// a procedure that takes 60000 arguments, then a call to it
		const uint8_t bytes[] = {
			0, 0,                                       // immediates
			1, 0, 0, 0, 0, 0x60, 0xea, 0, 0,             // 1 procedure: not foreign, 0 locals, 60000 args, first_inst 0
			0, 0, 0, 0,                                  // globals, locals
			1, 0, INST_CALL, 0, 0,                       // 1 instruction: CALL 0
		};
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a procedure with 60000 arguments is refused");
		free(b.buffer);
	}

	{
		const uint8_t bytes[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, INST_JUMP, 0x10, 0x27 };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a jump outside the program is refused");
		free(b.buffer);
	}

	{
		// the native line() reads 4 arguments; this program declares it with none
		const uint8_t bytes[] = {
			0, 0,                                                // immediates
			1, 0, 1, 0, 0, 0, 0, 0, 0, 'l', 'i', 'n', 'e', 0,    // 1 foreign procedure "line", 0 args
			0, 0, 0, 0,                                          // globals, locals
			2, 0, INST_CALL, 0, 0, INST_HALT,
		};
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a native procedure declared with too few arguments is refused");
		free(b.buffer);
	}

	{
		// fill the stack, then call clear(), whose return value has nowhere to go
		uint8_t bytes[512];
		const uint8_t head[] = { 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 'c', 'l', 'e', 'a', 'r', 0, 0, 0, 0, 0 };
		size_t n = sizeof(head);
		memcpy(bytes, head, n);
		bytes[n++] = 1; bytes[n++] = 1; // 257 instructions
		for (int i = 0; i < 256; i++) bytes[n++] = INST_LOAD_NULL;
		bytes[n++] = INST_CALL; bytes[n++] = 0; bytes[n++] = 0;
		PQ_CompiledBlob b = hand_made(bytes, n);
		check(run(b, 1000), "a native procedure cannot push onto a full stack");
		free(b.buffer);
	}

	{
		const uint8_t bytes[] = { 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, INST_LOAD_NULL, INST_STORE_GLOBAL, 0xff, 0x01 };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a global past the program's globals is refused");
		free(b.buffer);
	}

	{
		const uint8_t bytes[] = { 1, 0, VALUE_STRING, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "an empty string constant is refused");
		free(b.buffer);
	}

	{
		const uint8_t bytes[] = { 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, INST_LOAD_NULL, INST_RETURN };
		PQ_CompiledBlob b = hand_made(bytes, sizeof(bytes));
		check(run(b, 100), "a return outside a procedure is refused");
		free(b.buffer);
	}

	// --- damaged copies of real programs ---

	const char* builtin = "var A[8]\nvar s = 0\ndefine add(a, b)\n{\n\treturn a + b\n}\n"
		"forever\n{\n\tvar i = 0\n\trepeat until i > 7\n\t{\n\t\tA[i] = add(i, s)\n\t\ti += 1\n\t}\n"
		"\ts = (s + 1) % 100\n\tif a_key()\n\t{\n\t\tfill_rect(A[1], A[2], 40, 40)\n\t}\n"
		"\ttext(10, 10, 2, 'HI')\n\tprint(s)\n\tpresent()\n}\n";

	{
		PQ_CompiledBlob b = compile(builtin);
		check(!had_error && !run(b, 20000), "a normal program runs without errors");
		corrupt("built-in program", b);
		free(b.buffer);
	}

	for (int i = 1; i < argc; i++)
	{
		char* source = read_file(argv[i]);

		if (!source)
		{
			printf("FAIL cannot read %s\n", argv[i]);
			failures++;
			continue;
		}

		PQ_CompiledBlob b = compile(source);
		check(!had_error, argv[i]);

		if (!had_error)
		{
			// the real program must still run as before: no error in 300,000 steps, every test() passing
			lang_passed = lang_failed = 0;
			check(!run(b, 300000) && lang_failed == 0, "  ...and runs 300,000 steps without an error");

			if (lang_passed)
			{
				printf("     %d of its test() checks passed\n", lang_passed);
			}

			corrupt(argv[i], b);
		}

		free(b.buffer);
		free(source);
	}

	free_blocks();
	printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);

	return failures ? 1 : 0;
}

#include <pq/compiler.c>
#include <pq/vm.c>
#include <runtime/canvas.c>
#include <runtime/state.c>
