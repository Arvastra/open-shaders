/* Compiles a list of shaders with Microsoft's D3DCompile, for precheck.py. Built with mingw, run under Wine or Windows.
 *
 *   compile_batch.exe <d3dcompiler dll> <shader root> <job file> <threads>
 *
 * Job file, one per line, tab separated: source, entry point, profile, flags, then NAME=VALUE defines.
 * Prints one line per finished job: "<index> ok|same|FAIL", then on FAIL the diagnostics and a line holding only "\x1e".
 * "same" = the preprocessed code equals an earlier job's, so it was not compiled twice (the game does the same).
 */
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <d3dcommon.h>
#include <d3dcompiler.h>

enum
{
	kMaxPath = 1024,
	kMaxDefines = 256,
	kMaxThreads = 64,
	kIncludeDepth = 128
};

typedef HRESULT(WINAPI* CompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
typedef HRESULT(WINAPI* PreprocessFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, ID3DBlob**, ID3DBlob**);

static CompileFn compileShader;
static PreprocessFn preprocessShader;
static const char* root;
static char** jobs;
static LONG jobCount, nextJob;
static uint64_t* seen;
static LONG seenCount;
static CRITICAL_SECTION lock;

static char* ReadWhole(const char* path, UINT* size)
{
	FILE* f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char* data = malloc(n + 1);
	*size = (UINT)fread(data, 1, n, f);
	data[*size] = 0;
	fclose(f);
	return data;
}

/* An include is looked up beside the file that names it, then below the shader root. */
typedef struct
{
	ID3DInclude base;
	struct
	{
		const void* data;
		char dir[kMaxPath];
	} open[kIncludeDepth];
	int count;
	char sourceDir[kMaxPath];
} Includes;

static HRESULT STDMETHODCALLTYPE OpenInclude(ID3DInclude* self, D3D_INCLUDE_TYPE type, LPCSTR name, LPCVOID parent, LPCVOID* data, UINT* size)
{
	(void)type;
	Includes* inc = (Includes*)self;
	const char* dir = inc->sourceDir;
	for (int i = inc->count - 1; i >= 0; --i)
		if (inc->open[i].data == parent) {
			dir = inc->open[i].dir;
			break;
		}
	char path[kMaxPath * 2];
	snprintf(path, sizeof path, "%s/%s", dir, name);
	char* text = ReadWhole(path, size);
	if (!text) {
		snprintf(path, sizeof path, "%s/%s", root, name);
		text = ReadWhole(path, size);
	}
	if (!text || inc->count == kIncludeDepth) {
		free(text);
		return E_FAIL;
	}
	inc->open[inc->count].data = text;
	for (char* p = path; *p; ++p)
		if (*p == '\\')
			*p = '/';
	*strrchr(path, '/') = 0;
	snprintf(inc->open[inc->count].dir, kMaxPath, "%s", path);
	++inc->count;
	*data = text;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE CloseInclude(ID3DInclude* self, LPCVOID data)
{
	Includes* inc = (Includes*)self;
	for (int i = inc->count - 1; i >= 0; --i)
		if (inc->open[i].data == data) {
			inc->open[i] = inc->open[--inc->count];
			break;
		}
	free((void*)data);
	return S_OK;
}

static ID3DIncludeVtbl includeVtbl = { OpenInclude, CloseInclude };

static uint64_t Hash(uint64_t h, const char* p, size_t n)
{
	while (n--)
		h = (h ^ (unsigned char)*p++) * 1099511628211ull;
	return h;
}

/* The code without #line directives, which only say where it came from. */
static uint64_t HashCode(uint64_t h, const char* p, size_t n)
{
	const char* end = p + n;
	while (p < end) {
		const char* nl = memchr(p, '\n', end - p);
		size_t len = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
		if (len < 5 || memcmp(p, "#line", 5) != 0)
			h = Hash(h, p, len);
		p += len;
	}
	return h;
}

static void Report(LONG job, const char* result, ID3DBlob* why, const char* text)
{
	EnterCriticalSection(&lock);
	printf("%ld %s\n", job, result);
	if (strcmp(result, "FAIL") == 0)
		printf("%s\n\x1e\n", why ? (const char*)why->lpVtbl->GetBufferPointer(why) : text);
	fflush(stdout);
	LeaveCriticalSection(&lock);
}

static void RunJob(LONG index)
{
	char* fields[4];
	D3D_SHADER_MACRO macros[kMaxDefines + 1];
	int macroCount = 0, field = 0;
	for (char *next, *p = jobs[index]; p; p = next) {
		next = strchr(p, '\t');
		if (next)
			*next++ = 0;
		if (field < 4) {
			fields[field++] = p;
			continue;
		}
		if (!*p || macroCount == kMaxDefines)
			continue;
		char* value = strchr(p, '=');
		if (value)
			*value++ = 0;
		macros[macroCount].Name = p;
		macros[macroCount++].Definition = value ? value : "";
	}
	macros[macroCount].Name = macros[macroCount].Definition = NULL;
	if (field < 4) {
		Report(index, "FAIL", NULL, "unreadable job line");
		return;
	}

	char path[kMaxPath];
	snprintf(path, sizeof path, "%s/%s", root, fields[0]);
	UINT size = 0;
	char* source = ReadWhole(path, &size);
	if (!source) {
		Report(index, "FAIL", NULL, "source file not found");
		return;
	}
	Includes* inc = calloc(1, sizeof *inc);
	inc->base.lpVtbl = &includeVtbl;
	snprintf(inc->sourceDir, kMaxPath, "%s", path);
	*strrchr(inc->sourceDir, '/') = 0;

	ID3DBlob *code = NULL, *errors = NULL, *binary = NULL;
	if (FAILED(preprocessShader(source, size, fields[0], macros, &inc->base, &code, &errors))) {
		Report(index, "FAIL", errors, "the preprocessor failed without a message");
	} else {
		uint64_t h = 14695981039346656037ull;
		for (int i = 1; i < 4; ++i)
			h = Hash(h, fields[i], strlen(fields[i]) + 1);
		h = HashCode(h, code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code));
		BOOL known = FALSE;
		EnterCriticalSection(&lock);
		for (LONG i = 0; i < seenCount && !known; ++i)
			known = seen[i] == h;
		if (!known)
			seen[seenCount++] = h;
		LeaveCriticalSection(&lock);
		if (known) {
			Report(index, "same", NULL, NULL);
		} else {
			if (errors)
				errors->lpVtbl->Release(errors);
			errors = NULL;
			HRESULT hr = compileShader(code->lpVtbl->GetBufferPointer(code), code->lpVtbl->GetBufferSize(code), fields[0], NULL, NULL,
				fields[1], fields[2], strtoul(fields[3], NULL, 10), 0, &binary, &errors);
			Report(index, FAILED(hr) ? "FAIL" : "ok", errors, "the compiler failed without a message");
		}
	}
	if (code)
		code->lpVtbl->Release(code);
	if (errors)
		errors->lpVtbl->Release(errors);
	if (binary)
		binary->lpVtbl->Release(binary);
	free(inc);
	free(source);
}

static unsigned __stdcall Work(void* unused)
{
	(void)unused;
	for (LONG i; (i = InterlockedIncrement(&nextJob) - 1) < jobCount;)
		RunJob(i);
	return 0;
}

int main(int argc, char** argv)
{
	if (argc != 5)
		return fprintf(stderr, "usage: compile_batch <d3dcompiler dll> <shader root> <job file> <threads>\n"), 2;
	HMODULE dll = LoadLibraryA(argv[1]);
	if (!dll)
		return fprintf(stderr, "cannot load %s (%lu)\n", argv[1], GetLastError()), 2;
	compileShader = (CompileFn)(void*)GetProcAddress(dll, "D3DCompile");
	preprocessShader = (PreprocessFn)(void*)GetProcAddress(dll, "D3DPreprocess");
	root = argv[2];
	UINT size = 0;
	char* list = ReadWhole(argv[3], &size);
	if (!compileShader || !preprocessShader || !list)
		return fprintf(stderr, "compiler functions or job file missing\n"), 2;
	for (char* p = list; *p; ++p)
		jobCount += *p == '\n';
	jobs = calloc(jobCount + 1, sizeof *jobs);
	seen = calloc(jobCount + 1, sizeof *seen);
	char* p = list;
	for (LONG i = 0; i < jobCount; ++i) {
		jobs[i] = p;
		p = strchr(p, '\n');
		*p++ = 0;
	}
	InitializeCriticalSection(&lock);
	SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
	int threads = atoi(argv[4]);
	if (threads < 1)
		threads = 1;
	if (threads > kMaxThreads)
		threads = kMaxThreads;
	HANDLE handles[kMaxThreads];
	for (int i = 0; i < threads; ++i)
		handles[i] = (HANDLE)_beginthreadex(NULL, 0, Work, NULL, 0, NULL);
	WaitForMultipleObjects(threads, handles, TRUE, INFINITE);
	return 0;
}
