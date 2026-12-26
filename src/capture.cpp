// Кадр забираем прямо из Direct3D 9. Lua рисует картинку камеры в текстуру и «очищает» её условным цветом.
// Эту очистку мы не выполняем, а в этот момент копируем текстуру. Так порядок верный и при многопоточном рендере.
#include "ztphone.h"
#include <d3d9.h>
#include <psapi.h>
#include "minhook/include/MinHook.h"

typedef HRESULT(STDMETHODCALLTYPE* ClearFn)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* ResetFn)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* ResetExFn)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);
static ClearFn oClear;
static ResetFn oReset;
static ResetExFn oResetEx;

static SRWLOCK g_lock = SRWLOCK_INIT;   // метки, готовые кадры, счётчики
static std::deque<Mark> g_marks;
static std::deque<Frame> g_ready;
static std::vector<Frame> g_pool;
static uint8_t g_token;
static int g_w, g_h, g_nMarks, g_nGot, g_nDrop;
static bool g_done;
static std::string g_err;
static volatile LONG g_armed;           // ждём метки
static volatile LONG g_free;            // попросили отпустить видеопамять

// Всё, что ниже, трогает только поток, который вызывает Direct3D
struct Slot { IDirect3DSurface9 *rt = nullptr, *sys = nullptr; IDirect3DQuery9* q = nullptr; bool busy = false; double t = 0; };
static const int SLOTS = 4;
static Slot g_slot[SLOTS];
static int g_head, g_tail;              // кольцо: head - самый старый занятый
static IDirect3DDevice9* g_dev;         // без AddRef: только чтобы сравнить
static D3DFORMAT g_fmt;
static SRWLOCK g_d3d = SRWLOCK_INIT;
static __thread bool t_inside;          // наши собственные вызовы

template <class T> static void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }
static void FreeSlots()
{
	for (auto& s : g_slot) { Rel(s.q); Rel(s.rt); Rel(s.sys); s.busy = false; }
	g_head = g_tail = 0; g_dev = nullptr;
}
static void Fail(const std::string& e) { Lock l(g_lock); if (g_err.empty()) g_err = e; }

static bool MakeSlots(IDirect3DDevice9* dev, D3DFORMAT fmt, int w, int h)
{
	FreeSlots();
	for (auto& s : g_slot) {
		HRESULT hr = dev->CreateRenderTarget(w, h, fmt, D3DMULTISAMPLE_NONE, 0, FALSE, &s.rt, nullptr);
		if (SUCCEEDED(hr)) hr = dev->CreateOffscreenPlainSurface(w, h, fmt, D3DPOOL_SYSTEMMEM, &s.sys, nullptr);
		if (FAILED(hr)) { FreeSlots(); Fail(Err("видеопамять", hr)); return false; }
		dev->CreateQuery(D3DQUERYTYPE_EVENT, &s.q); // без запроса просто подождём кадр
	}
	g_dev = dev; g_fmt = fmt;
	return true;
}

// Самый старый кадр: из видеопамяти в обычную. wait - ждать, пока карта закончит
static bool Collect(IDirect3DDevice9* dev, bool wait)
{
	Slot& s = g_slot[g_head];
	if (!s.busy) return false;
	if (!wait && s.q && s.q->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) return false;
	s.busy = false;
	g_head = (g_head + 1) % SLOTS;
	HRESULT hr = dev->GetRenderTargetData(s.rt, s.sys);
	D3DLOCKED_RECT r;
	if (SUCCEEDED(hr)) hr = s.sys->LockRect(&r, nullptr, D3DLOCK_READONLY);
	if (FAILED(hr)) { Lock l(g_lock); g_nDrop++; return true; }
	Frame f;
	{
		Lock l(g_lock);
		if (g_ready.size() >= 8) { g_nDrop++; s.sys->UnlockRect(); return true; } // кодировщик не успевает
		if (!g_pool.empty()) { f = std::move(g_pool.back()); g_pool.pop_back(); }
	}
	f.t = s.t; f.pitch = g_w * 4; f.rgba = g_fmt == D3DFMT_A8B8G8R8 || g_fmt == D3DFMT_X8B8G8R8;
	f.px.resize((size_t)f.pitch * g_h);
	for (int y = 0; y < g_h; y++) memcpy(&f.px[(size_t)y * f.pitch], (const uint8_t*)r.pBits + (ptrdiff_t)y * r.Pitch, f.pitch);
	s.sys->UnlockRect();
	Lock l(g_lock);
	g_ready.push_back(std::move(f)); g_nGot++;
	return true;
}

static bool OnMark(IDirect3DDevice9* dev, uint8_t token)
{
	Mark m{}; bool found = false;
	{
		Lock l(g_lock);
		for (size_t i = 0; i < g_marks.size(); i++) if (g_marks[i].token == token) {
			m = g_marks[i]; found = true; g_nDrop += (int)i;
			g_marks.erase(g_marks.begin(), g_marks.begin() + i + 1);
			break;
		}
		if (found) g_nMarks++;
	}
	if (!found) return false; // чужая очистка такого же цвета
	Lock d(g_d3d);
	t_inside = true;
	if (m.last) {
		while (Collect(dev, true)) {}
		FreeSlots();
		InterlockedExchange(&g_armed, 0);
		Lock l(g_lock); g_done = true;
	} else {
		IDirect3DSurface9* src = nullptr;
		D3DSURFACE_DESC desc;
		if (SUCCEEDED(dev->GetRenderTarget(0, &src)) && src && SUCCEEDED(src->GetDesc(&desc))) {
			bool ok = desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8 || desc.Format == D3DFMT_A8B8G8R8 || desc.Format == D3DFMT_X8B8G8R8;
			if (!ok) Fail("формат текстуры " + std::to_string((int)desc.Format));
			else if ((int)desc.Width < g_w || (int)desc.Height < g_h) Fail("текстура меньше кадра");
			else if ((g_dev == dev && g_fmt == desc.Format && g_slot[0].rt) || MakeSlots(dev, desc.Format, g_w, g_h)) {
				while (Collect(dev, false)) {}
				Slot* s = &g_slot[g_tail];
				if (s->busy) { Collect(dev, true); } // кольцо полное: ждём самый старый
				RECT rc = { 0, 0, g_w, g_h };
				HRESULT hr = dev->StretchRect(src, &rc, s->rt, nullptr, D3DTEXF_NONE);
				if (SUCCEEDED(hr)) {
					if (s->q) s->q->Issue(D3DISSUE_END);
					s->busy = true; s->t = m.t; g_tail = (g_tail + 1) % SLOTS;
				} else Fail(Err("копия кадра", hr));
			}
		}
		Rel(src);
	}
	t_inside = false;
	return true;
}

static HRESULT STDMETHODCALLTYPE hkClear(IDirect3DDevice9* dev, DWORD n, const D3DRECT* rc, DWORD flags, D3DCOLOR c, float z, DWORD st)
{
	if (!t_inside) {
		if (g_free) { Lock d(g_d3d); if (InterlockedExchange(&g_free, 0)) FreeSlots(); } // до метки: у новой записи другой размер
		if (g_armed && (flags & D3DCLEAR_TARGET) && ((c >> 16) & 255) == MARK_RB && (c & 255) == MARK_RB && OnMark(dev, (c >> 8) & 255)) return D3D_OK;
	}
	return oClear(dev, n, rc, flags, c, z, st);
}
// Игра сбрасывает устройство (сменили разрешение, свернули окно): наша видеопамять помешала бы ей
static HRESULT STDMETHODCALLTYPE hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* p)
{
	{ Lock d(g_d3d); FreeSlots(); }
	return oReset(dev, p);
}
static HRESULT STDMETHODCALLTYPE hkResetEx(IDirect3DDevice9Ex* dev, D3DPRESENT_PARAMETERS* p, D3DDISPLAYMODEEX* m)
{
	{ Lock d(g_d3d); FreeSlots(); }
	return oResetEx(dev, p, m);
}

// ---------------------------------------------------------------- где устройство игры
static bool InD3D9(void* p)
{
	HMODULE m = nullptr;
	if (!p || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &m) || !m) return false;
	wchar_t path[MAX_PATH]; path[0] = 0;
	GetModuleFileNameW(m, path, MAX_PATH);
	const wchar_t* b = wcsrchr(path, L'\\'); b = b ? b + 1 : path;
	return _wcsicmp(b, L"d3d9.dll") == 0;
}
static bool Readable(const void* p, size_t n)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery(p, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
	return (const char*)p + n <= (const char*)mi.BaseAddress + mi.RegionSize;
}
// Движок хранит указатель на устройство в своих данных. Берём его оттуда, ничего нового не создавая
static IDirect3DDevice9* FindDevice()
{
	HMODULE m = GetModuleHandleW(L"shaderapidx9.dll");
	if (!m) return nullptr;
	auto* dos = (IMAGE_DOS_HEADER*)m;
	auto* nt = (IMAGE_NT_HEADERS*)((char*)m + dos->e_lfanew);
	auto* sec = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
		if (!(sec[i].Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
		void** b = (void**)((char*)m + sec[i].VirtualAddress);
		size_t n = sec[i].Misc.VirtualSize / sizeof(void*);
		for (size_t k = 0; k < n; k++) {
			if ((k & 511) == 0 && !Readable(b + k, sizeof(void*))) { k += 511; continue; }
			void** o = (void**)b[k];
			if (!o || ((uintptr_t)o & (sizeof(void*) - 1)) || (uintptr_t)o < 0x10000 || !Readable(o, sizeof(void*))) continue;
			void** vt = (void**)*o;
			if (!vt || ((uintptr_t)vt & (sizeof(void*) - 1)) || !Readable(vt, 119 * sizeof(void*))) continue;
			if (!InD3D9(vt[0]) || !InD3D9(vt[2]) || !InD3D9(vt[16]) || !InD3D9(vt[43])) continue;
			IDirect3DDevice9* dev = nullptr;
			if (SUCCEEDED(((IUnknown*)o)->QueryInterface(IID_IDirect3DDevice9, (void**)&dev)) && dev) return dev;
		}
	}
	return nullptr;
}
// Запасной путь: своё крошечное устройство, код методов у всех устройств общий
static IDirect3DDevice9* DummyDevice(HWND& wnd)
{
	HMODULE m = GetModuleHandleW(L"d3d9.dll");
	auto create = m ? (IDirect3D9 * (WINAPI*)(UINT)) GetProcAddress(m, "Direct3DCreate9") : nullptr;
	IDirect3D9* d = create ? create(D3D_SDK_VERSION) : nullptr;
	if (!d) return nullptr;
	wnd = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
	D3DPRESENT_PARAMETERS p = {};
	p.Windowed = TRUE; p.SwapEffect = D3DSWAPEFFECT_DISCARD; p.hDeviceWindow = wnd; p.BackBufferWidth = p.BackBufferHeight = 16;
	IDirect3DDevice9* dev = nullptr;
	for (D3DDEVTYPE t : { D3DDEVTYPE_HAL, D3DDEVTYPE_NULLREF }) {
		if (SUCCEEDED(d->CreateDevice(0, t, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | D3DCREATE_MULTITHREADED, &p, &dev)) && dev) break;
		dev = nullptr;
	}
	d->Release();
	return dev;
}

bool HookInit(std::string& err)
{
	static int done; // 1 готово, -1 не вышло
	static std::string why;
	if (done) { err = why; return done > 0; }
	done = -1;
	HWND wnd = nullptr;
	IDirect3DDevice9* dev = FindDevice();
	if (!dev) dev = DummyDevice(wnd);
	if (!dev) { why = err = "Direct3D 9 не найден"; done = 0; return false; } // может появиться позже
	void** vt = *(void***)dev;
	void *clear = vt[43], *reset = vt[16], *resetEx = nullptr;
	IDirect3DDevice9Ex* ex = nullptr;
	if (SUCCEEDED(dev->QueryInterface(IID_IDirect3DDevice9Ex, (void**)&ex)) && ex) { resetEx = (*(void***)ex)[132]; ex->Release(); }
	dev->Release();
	if (wnd) DestroyWindow(wnd);
	MH_STATUS s = MH_Initialize();
	if (s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED) s = MH_CreateHook(clear, (void*)hkClear, (void**)&oClear);
	if (s == MH_OK) s = MH_CreateHook(reset, (void*)hkReset, (void**)&oReset);
	if (s == MH_OK && resetEx && resetEx != reset) MH_CreateHook(resetEx, (void*)hkResetEx, (void**)&oResetEx);
	if (s == MH_OK) s = MH_EnableHook(MH_ALL_HOOKS);
	if (s != MH_OK) { why = err = std::string("перехват Direct3D: ") + MH_StatusToString(s); return false; }
	done = 1;
	return true;
}

bool CaptureStart(int w, int h, std::string& err)
{
	if (!HookInit(err)) return false;
	{ Lock d(g_d3d); Lock l(g_lock); g_w = w; g_h = h; g_marks.clear(); g_ready.clear(); g_pool.clear(); g_nMarks = g_nGot = g_nDrop = 0; g_done = false; g_err.clear(); }
	InterlockedExchange(&g_free, 1); // размеры могли смениться
	InterlockedExchange(&g_armed, 1);
	return true;
}
uint8_t CaptureMark(double t, bool last)
{
	Lock l(g_lock);
	g_token = g_token % 250 + 1;
	if (g_marks.size() > 60) g_marks.pop_front(); // игра свёрнута и не рисует
	g_marks.push_back({ g_token, t, last });
	return g_token;
}
bool CapturePop(Frame& f)
{
	Lock l(g_lock);
	if (g_ready.empty()) return false;
	f = std::move(g_ready.front()); g_ready.pop_front();
	return true;
}
void CaptureRecycle(Frame& f) { Lock l(g_lock); if (g_pool.size() < 8) g_pool.push_back(std::move(f)); }
bool CaptureDone() { Lock l(g_lock); return g_done; }
void CaptureStop() { InterlockedExchange(&g_armed, 0); InterlockedExchange(&g_free, 1); }
void CaptureStats(int& marks, int& got, int& dropped, std::string& err) { Lock l(g_lock); marks = g_nMarks; got = g_nGot; dropped = g_nDrop; err = g_err; }
