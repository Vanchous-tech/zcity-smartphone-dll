// Мост в Lua: таблица ztphone. Модуль умеет только писать видео телефона в garrysmod/videos и ничего не отправляет.
#include "ztphone.h"
#include <shlobj.h>
#include "gmod/GarrysMod/Lua/Interface.h"
using namespace GarrysMod::Lua;

static std::wstring GameDir() // garrysmod/lua/bin/gmcl_ztphone_win64.dll -> garrysmod
{
	HMODULE m = nullptr; wchar_t p[1024] = L"";
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&GameDir, &m);
	GetModuleFileNameW(m, p, 1024);
	std::wstring s = p;
	for (int i = 0; i < 3; i++) { size_t k = s.find_last_of(L"\\/"); if (k == std::wstring::npos) break; s.resize(k); }
	return s;
}

// ---------------------------------------------------------------- согласие на микрофон
// Спрашивает сама программа, а не Lua: чужой сервер не сможет включить микрофон молча
static volatile LONG g_asking;
static std::wstring ConsentPath()
{
	wchar_t p[MAX_PATH] = L"";
	if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, p))) return L"";
	return std::wstring(p) + L"\\ztphone";
}
static int Consent() // 1 да, 0 нет, -1 не спрашивали
{
	HANDLE f = CreateFileW((ConsentPath() + L"\\mic.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE) return -1;
	char c = 0; DWORD n = 0; ReadFile(f, &c, 1, &n, nullptr); CloseHandle(f);
	return n && c == '1' ? 1 : 0;
}
static DWORD WINAPI Ask(void*)
{
	int r = MessageBoxW(nullptr,
		L"Записывать ваш микрофон в видео, которые вы снимаете камерой телефона?\n\n"
		L"Звук попадает только в файл garrysmod\\videos на этом компьютере. Модуль его никуда не отправляет, "
		L"но файлы игры могут читать скрипты сервера, на котором вы играете. Соглашайтесь, только если доверяете своим серверам.\n\n"
		L"В телефоне есть переключатель «Микрофон только в войс-чате»: с ним в файл попадает лишь то, что вы сказали "
		L"в голосовой чат, всё остальное время пишется тишина.\n\n"
		L"Передумать можно в любой момент: удалите файл %LOCALAPPDATA%\\ztphone\\mic.txt.",
		L"Garry's Mod: телефон", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND | MB_DEFBUTTON2);
	std::wstring d = ConsentPath();
	CreateDirectoryW(d.c_str(), nullptr);
	HANDLE f = CreateFileW((d + L"\\mic.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	if (f != INVALID_HANDLE_VALUE) { DWORD n; WriteFile(f, r == IDYES ? "1" : "0", 1, &n, nullptr); CloseHandle(f); }
	InterlockedExchange(&g_asking, 0);
	return 0;
}

// ---------------------------------------------------------------- функции для Lua
static double Num(ILuaBase* LUA, const char* k, double def, double lo, double hi)
{
	LUA->GetField(1, k);
	double v = LUA->IsType(-1, Type::Number) ? LUA->GetNumber(-1) : def;
	LUA->Pop();
	return v < lo ? lo : v > hi ? hi : v == v ? v : def;
}
static void Str(ILuaBase* LUA, const char* k, const std::string& s) { LUA->PushString(s.c_str()); LUA->SetField(-2, k); }
static void Nmb(ILuaBase* LUA, const char* k, double v) { LUA->PushNumber(v); LUA->SetField(-2, k); }

// start{ name, w, h, fps, kbps, game, mic, hw } -> имя файла или false, причина
LUA_FUNCTION(L_Start)
{
	LUA->CheckType(1, Type::Table);
	RecParams p;
	p.w = (int)Num(LUA, "w", 720, 64, 1920) & ~1; p.h = (int)Num(LUA, "h", 1280, 64, 1920) & ~1;
	p.fps = (int)Num(LUA, "fps", 30, 5, 60); p.kbps = (int)Num(LUA, "kbps", 8000, 500, 16000);
	p.game = (float)Num(LUA, "game", 1, 0, 2); p.mic = (float)Num(LUA, "mic", 0, 0, 4); p.maxSec = (int)Num(LUA, "max", 180, 1, 900);
	LUA->GetField(1, "hw"); p.hw = LUA->GetBool(-1); LUA->Pop();
	std::string err; char name[64] = "phone_"; int n = 6;
	LUA->GetField(1, "name");
	const char* s = LUA->IsType(-1, Type::String) ? LUA->GetString(-1) : "";
	for (; s && *s && n < 56; s++) if ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '-' || *s == '_') name[n++] = *s;
	name[n] = 0;
	LUA->Pop();
	if (p.mic > 0 && Consent() != 1) p.mic = 0;
	std::wstring dir = GameDir() + L"\\videos";
	CreateDirectoryW(dir.c_str(), nullptr);
	std::string file;
	for (int i = 1; i < 100; i++) { // чужих файлов не трогаем
		file = std::string(name) + (i > 1 ? "_" + std::to_string(i) : "") + ".mp4";
		p.path = dir + L"\\" + std::wstring(file.begin(), file.end());
		if (GetFileAttributesW(p.path.c_str()) == INVALID_FILE_ATTRIBUTES) break;
		p.path.clear();
	}
	bool ok = false;
	ULARGE_INTEGER left; // в запасе должно остаться хотя бы 500 МБ
	bool full = GetDiskFreeSpaceExW(dir.c_str(), &left, nullptr, nullptr) && left.QuadPart / 1048576 < 500 + (ULONGLONG)p.kbps * p.maxSec / 8192;
	if (p.path.empty()) err = "нет свободного имени"; else if (full) err = "мало места на диске"; else ok = RecStart(p, err);
	if (ok) { LUA->PushString(file.c_str()); return 1; }
	LUA->PushBool(false); LUA->PushString(err.c_str());
	return 2;
}
// mark(последняя) -> r, g, b для render.Clear или nil
LUA_FUNCTION(L_Mark)
{
	uint8_t k = RecMark(LUA->GetBool(1));
	if (!k) return 0;
	LUA->PushNumber(MARK_RB); LUA->PushNumber(k); LUA->PushNumber(MARK_RB);
	return 3;
}
LUA_FUNCTION(L_Stop) { RecAbort(); return 0; }
// talk(говорит) -> ничего. Пока false, микрофон пишет в файл тишину. Звук игры это не трогает
LUA_FUNCTION(L_Talk) { RecTalk(LUA->GetBool(1)); return 0; }
LUA_FUNCTION(L_Status)
{
	RecStatus s = RecGet();
	LUA->CreateTable();
	Str(LUA, "state", s.state); Str(LUA, "err", s.err); Str(LUA, "game", s.game); Str(LUA, "mic", s.mic); Str(LUA, "enc", s.enc); Str(LUA, "file", s.file);
	Nmb(LUA, "frames", s.frames); Nmb(LUA, "dropped", s.dropped); Nmb(LUA, "secs", s.secs); Nmb(LUA, "size", s.size);
	LUA->PushBool(RecActive()); LUA->SetField(-2, "active");
	return 1;
}
// mic(спросить) -> "yes" | "no" | "ask" | "wait"
LUA_FUNCTION(L_Mic)
{
	int c = Consent();
	if (LUA->GetBool(1) && c != 1 && !InterlockedExchange(&g_asking, 1)) {
		HANDLE t = CreateThread(nullptr, 0, Ask, nullptr, 0, nullptr);
		if (t) CloseHandle(t); else g_asking = 0;
	}
	LUA->PushString(g_asking ? "wait" : c == 1 ? "yes" : c == 0 ? "no" : "ask");
	return 1;
}

GMOD_MODULE_OPEN()
{
	// Перехваты живут до закрытия игры, поэтому и сам файл из памяти не выгружаем
	HMODULE m = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&GameDir, &m);
	LUA->PushSpecial(SPECIAL_GLOB);
	LUA->CreateTable();
	Nmb(LUA, "version", 1);
	struct { const char* n; CFunc f; } fn[] = { { "start", L_Start }, { "mark", L_Mark }, { "stop", L_Stop }, { "status", L_Status }, { "mic", L_Mic }, { "talk", L_Talk } };
	for (auto& x : fn) { LUA->PushCFunction(x.f); LUA->SetField(-2, x.n); }
	LUA->SetField(-2, "ztphone");
	LUA->Pop();
	return 0;
}
GMOD_MODULE_CLOSE()
{
	(void)LUA;
	RecAbort();
	RecWait(5000); // дописать файл, если отключились посреди записи
	return 0;
}
