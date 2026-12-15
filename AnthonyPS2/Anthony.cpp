// Win32Project1.cpp : アプリケーションのエントリ ポイントを定義します。
//

#include "stdafx.h"
#include "mcio.h"
#include "usbd.h"
#include "Anthony.h"
#include "device.h"
#include "Atlconv.h"
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")	//CommandLineToArgvW

constexpr int MAX_LOADSTRING = 100;

// グローバル変数:
HINSTANCE hInst;								// 現在のインターフェイス
TCHAR szTitle[MAX_LOADSTRING];					// タイトル バーのテキスト
TCHAR szWindowClass[MAX_LOADSTRING];			// メイン ウィンドウ クラス名
HWND m_hWnd;									//ウインドウハンドル
HANDLE hThread = NULL;
BOOL isThreadRunning = FALSE;
PS2MEMORYCARD byteMemDat;	//メモリーカードデータ格納先

// このコード モジュールに含まれる関数の宣言を転送します:
//ATOM				MyRegisterClass(HINSTANCE hInstance);
BOOL				InitInstance(HINSTANCE, int);
INT_PTR CALLBACK	About(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK DialogProc(
	_In_  HWND hwndDlg,
	_In_  UINT uMsg,
	_In_  WPARAM wParam,
	_In_  LPARAM lParam
);

DWORD WINAPI ReadorWrite(LPVOID lpParam);

BOOL ReadFromFile();
BOOL LoadImageFile(LPCWSTR pwszFilePath);
static void SetStatus(LPCTSTR status);
BOOL ReadFromCard();
BOOL WriteToCard();
BOOL WriteToFile();
BOOL FormatCard();
BOOL AddSavesToCard();
BOOL SetupWinUsb(DEVICE_DATA* deviceData);

void SetProgressBar(int);
void SetProgressBarPos(int pos);
BOOL UpdateDataListfromCard(PS2MEMORYCARD* data);
BOOL UpdateDataList(PS2MEMORYCARD* data);

int APIENTRY _tWinMain(_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPTSTR    lpCmdLine,
	_In_ int       nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);

	// TODO: ここにコードを挿入してください。
	MSG msg;
	HACCEL hAccelTable;

	// グローバル文字列を初期化しています。
	LoadString(hInstance, IDS_APP_TITLE, szTitle, MAX_LOADSTRING);
	LoadString(hInstance, IDC_WIN32PROJECT1, szWindowClass, MAX_LOADSTRING);
	//	MyRegisterClass(hInstance);

		// アプリケーションの初期化を実行します:
	if (!InitInstance(hInstance, nCmdShow))
	{
		return FALSE;
	}

	//.ps2ファイルをダブルクリック(または「プログラムから開く」)で起動された場合は、
	//「from File」でそのファイルを選んだのと同じように読み込む
	//(__wargvはビルド設定によって空になることがあるため、コマンドラインを直接解析する)
	{
		int argc = 0;
		LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
		if (argv != NULL)
		{
			if (argc >= 2 && argv[1][0] != L'\0')
			{
				LoadImageFile(argv[1]);
			}
			LocalFree(argv);
		}
	}

	hAccelTable = LoadAccelerators(hInstance, MAKEINTRESOURCE(IDC_WIN32PROJECT1));

	// メイン メッセージ ループ:
	while (GetMessage(&msg, NULL, 0, 0))
	{
		if (!TranslateAccelerator(msg.hwnd, hAccelTable, &msg))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	return (int)msg.wParam;
}



//
//  関数: MyRegisterClass()
//
//  目的: ウィンドウ クラスを登録します。
//
//ATOM MyRegisterClass(HINSTANCE hInstance)
//{
//	WNDCLASSEX wcex;
//
//	wcex.cbSize = sizeof(WNDCLASSEX);
//
//	wcex.style			= CS_HREDRAW | CS_VREDRAW;
//	wcex.lpfnWndProc	= WndProc;
//	wcex.cbClsExtra		= 0;
//	wcex.cbWndExtra		= 0;
//	wcex.hInstance		= hInstance;
//	wcex.hIcon			= LoadIcon(hInstance, MAKEINTRESOURCE(IDI_WIN32PROJECT1));
//	wcex.hCursor		= LoadCursor(NULL, IDC_ARROW);
//	wcex.hbrBackground	= (HBRUSH)(COLOR_WINDOW+1);
//	wcex.lpszMenuName	= MAKEINTRESOURCE(IDC_WIN32PROJECT1);
//	wcex.lpszClassName	= szWindowClass;
//	wcex.hIconSm		= LoadIcon(wcex.hInstance, MAKEINTRESOURCE(IDI_SMALL));
//
//	return RegisterClassEx(&wcex);
//}

//
//   関数: InitInstance(HINSTANCE, int)
//
//   目的: インスタンス ハンドルを保存して、メイン ウィンドウを作成します。
//
//   コメント:
//
//        この関数で、グローバル変数でインスタンス ハンドルを保存し、
//        メイン プログラム ウィンドウを作成および表示します。
//
BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
	HWND hWnd;

	hInst = hInstance; // グローバル変数にインスタンス処理を格納します。

	hWnd = CreateDialog(hInstance, MAKEINTRESOURCE(IDD_MAINDIALOG), NULL, DialogProc);
	m_hWnd = hWnd;

	if (!hWnd)
	{
		return FALSE;
	}

	ShowWindow(hWnd, nCmdShow);
	UpdateWindow(hWnd);

	return TRUE;
}

INT_PTR CALLBACK DialogProc(
	_In_  HWND hDlg,
	_In_  UINT uMsg,
	_In_  WPARAM wParam,
	_In_  LPARAM lParam
)
{
	UNREFERENCED_PARAMETER(lParam);
	switch (uMsg)
	{
	case WM_INITDIALOG:
		//全列削除
		while (Header_GetItemCount(ListView_GetHeader(GetDlgItem(hDlg, IDC_LIST2))))
			ListView_DeleteColumn(GetDlgItem(hDlg, IDC_LIST2), 0);

		//列作成
		{
			LV_COLUMN lvcol = { 0, };
			TCHAR Title[255];
			TCHAR StartBlock[255];

			lvcol.mask = LVCF_FMT | LVCF_WIDTH | LVCF_TEXT | LVCF_SUBITEM;
			lvcol.fmt = LVCFMT_LEFT;
			lvcol.cx = 100;
			if (LoadString(hInst, IDS_COLUMN_TITLE, Title, sizeof(Title) / sizeof(Title[0])))
			{
				lvcol.pszText = Title;
			}
			lvcol.iSubItem = 0;
			ListView_InsertColumn(GetDlgItem(hDlg, IDC_LIST2), 0, &lvcol);
			if (LoadString(hInst, IDS_COLUMN_STARTBLOCK, StartBlock, sizeof(StartBlock) / sizeof(StartBlock[0])))
			{
				lvcol.pszText = StartBlock;
			}
			lvcol.iSubItem = 1;
			ListView_InsertColumn(GetDlgItem(hDlg, IDC_LIST2), 1, &lvcol);
		}
		return (INT_PTR)TRUE;

	case WM_COMMAND:
		if (LOWORD(wParam) == IDEXIT || LOWORD(wParam) == IDCANCEL)
		{
			DestroyWindow(hDlg);
			return (INT_PTR)TRUE;
		}
		else
		{
			switch ((WPARAM)wParam)
			{
			case IDC_BUTTON_FROMFILE:
			case IDC_BUTTON_FROMCARD:
			case IDC_BUTTON_TOFILE:
			case IDC_BUTTON_TOCARD:
			case IDC_BUTTON_FORMAT:
			case IDC_BUTTON_ADDSAVES:
				//Read or Write
				if (!isThreadRunning) // スレッドが実行中でない場合にのみ新しいスレッドを作成
				{
					isThreadRunning = TRUE;
					hThread = CreateThread(NULL, 0, ReadorWrite, (LPVOID)wParam, 0, NULL);
					if (hThread == NULL)
					{
						isThreadRunning = FALSE;
						MessageBox(m_hWnd, L"Failed to create thread", szTitle, MB_OK);
					}
				}
				break;
			}
		}
		break;
	case WM_DESTROY:
		PostQuitMessage(0);
		break;
	}
	return (INT_PTR)FALSE;
}

//読み込んだファイル名(タイトルバー表示用)
static TCHAR g_loadedName[MAX_PATH] = { 0 };

//タイトルバーに現在の処理状況を表示(NULLで元に戻す)
static void SetStatus(LPCTSTR status)
{
	TCHAR base[MAX_PATH + MAX_LOADSTRING + 8];
	if (g_loadedName[0])
		_stprintf_s(base, sizeof(base) / sizeof(base[0]), _T("%s - %s"), szTitle, g_loadedName);
	else
		_tcscpy_s(base, sizeof(base) / sizeof(base[0]), szTitle);
	if (status == NULL)
	{
		SetWindowText(m_hWnd, base);
		return;
	}
	TCHAR buf[MAX_PATH + 512];
	_stprintf_s(buf, sizeof(buf) / sizeof(buf[0]), _T("%s - %s"), base, status);
	SetWindowText(m_hWnd, buf);
}

DWORD WINAPI ReadorWrite(LPVOID lpParam)
{
	HRESULT hResult = CoInitialize(NULL);

	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FROMFILE), FALSE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FROMCARD), FALSE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_TOFILE), FALSE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_TOCARD), FALSE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FORMAT), FALSE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_ADDSAVES), FALSE);

	WPARAM wParam = (WPARAM)lpParam;

	if (LOWORD(wParam) == IDC_BUTTON_FROMFILE)
	{
		ReadFromFile();
	}
	else if (LOWORD(wParam) == IDC_BUTTON_FROMCARD)
	{
		ReadFromCard();
	}
	else if (LOWORD(wParam) == IDC_BUTTON_TOFILE)
	{
		WriteToFile();
	}
	else if (LOWORD(wParam) == IDC_BUTTON_TOCARD)
	{
		WriteToCard();
	}
	else if (LOWORD(wParam) == IDC_BUTTON_FORMAT)
	{
		FormatCard();
	}
	else if (LOWORD(wParam) == IDC_BUTTON_ADDSAVES)
	{
		AddSavesToCard();
	}

	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FROMFILE), TRUE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FROMCARD), TRUE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_TOFILE), TRUE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_TOCARD), TRUE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_FORMAT), TRUE);
	EnableWindow(GetDlgItem(m_hWnd, IDC_BUTTON_ADDSAVES), TRUE);

	isThreadRunning = FALSE; // スレッドの実行が終了したことを示す
	WaitForSingleObject(hThread, INFINITE);
	CloseHandle(hThread);
	hThread = NULL;

	CoUninitialize();
	return 0;
}

// バージョン情報ボックスのメッセージ ハンドラーです。
INT_PTR CALLBACK About(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	UNREFERENCED_PARAMETER(lParam);
	switch (message)
	{
	case WM_INITDIALOG:
		return (INT_PTR)TRUE;

	case WM_COMMAND:
		if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)
		{
			EndDialog(hDlg, LOWORD(wParam));
			return (INT_PTR)TRUE;
		}
		break;
	}
	return (INT_PTR)FALSE;
}

//ファイルダイアログを表示する
static BOOL ShowFileDialog(IFileDialog** ppDlg, const COMDLG_FILTERSPEC* fileTypes, UINT fileTypeCount, BOOL isSaveDialog)
{
	HRESULT hr;
	if (isSaveDialog)
	{
		*ppDlg = NULL;
		hr = CoCreateInstance(CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(ppDlg));
		TCHAR strBuf[4];
		if (SUCCEEDED(hr) && *ppDlg != NULL && LoadString(hInst, IDS_DEFAULTEXTENSION, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
		{
			//save時に付加するデフォルト拡張子
			(*ppDlg)->SetDefaultExtension(strBuf);
		}
	}
	else
	{
		hr = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(ppDlg));
	}

	if (FAILED(hr) || *ppDlg == NULL) {
		MessageBox(m_hWnd, L"Failed to create file dialog", szTitle, MB_OK);
		return FALSE;
	}

	WCHAR cPath[MAX_PATH] = L"";
	GetCurrentDirectoryW(sizeof(cPath) / sizeof(cPath[0]), cPath);
	IShellItem* psiFolder;
	hr = SHCreateItemFromParsingName(cPath, NULL, IID_PPV_ARGS(&psiFolder));
	if (FAILED(hr)) {
		(*ppDlg)->Release();
		MessageBox(m_hWnd, L"Failed to create shell item from Parsing Name", szTitle, MB_OK);
		return FALSE;
	}

//	(*ppDlg)->SetFolder(psiFolder);
	(*ppDlg)->SetFileTypes(fileTypeCount, fileTypes);
	psiFolder->Release();

	hr = (*ppDlg)->Show(NULL);
	if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
		(*ppDlg)->Release();
		MessageBox(m_hWnd, L"Cancelled", szTitle, MB_OK);
		return FALSE;
	}

	return TRUE;
}

//ファイルパスを取得する
static BOOL GetFilePathFromDialog(IFileDialog* pDlg, LPOLESTR* pwszFilePath)
{
	IShellItem* pItem;
	HRESULT hr = pDlg->GetResult(&pItem);
	if (SUCCEEDED(hr))
	{
		hr = pItem->GetDisplayName(SIGDN_FILESYSPATH, pwszFilePath);
		pItem->Release();
		if (SUCCEEDED(hr))
		{
			return TRUE;
		}
		else
		{
			MessageBox(m_hWnd, L"Failed to get file path", szTitle, MB_OK);
		}
	}
	else
	{
		MessageBox(m_hWnd, L"Failed to get file result", szTitle, MB_OK);
	}
	return FALSE;
}

//指定されたパスの.ps2イメージを読み込む(「from File」とダブルクリック起動の共通処理)
BOOL LoadImageFile(LPCWSTR pwszFilePath)
{
	HANDLE hFile = CreateFile(pwszFilePath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		DWORD dwError = GetLastError();
		TCHAR szError[MAX_PATH + 128];
		_stprintf_s(szError, sizeof(szError) / sizeof(szError[0]), L"Failed to open file:\n%s\n\nError code: %d", pwszFilePath, dwError);
		MessageBox(m_hWnd, szError, szTitle, MB_OK);
		return FALSE;
	}

	LARGE_INTEGER liFileSize = { 0 };
	if (!GetFileSizeEx(hFile, &liFileSize) || liFileSize.QuadPart > (LONGLONG)sizeof(byteMemDat))
	{
		//バッファ(最大128MB+ECC)より大きいファイルは読まない
		TCHAR strBuf[512] = { 0 };
		LoadString(hInst, IDS_NOTSUPPORTOVER8MB, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));
		MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
		CloseHandle(hFile);
		return FALSE;
	}

	//前回読み込んだ大きいカードのデータが残らないようにクリア
	ZeroMemory(&byteMemDat, sizeof(byteMemDat));

	DWORD BytesRead;
	BOOL b = ReadFile(hFile, byteMemDat.Byte, (DWORD)liFileSize.QuadPart, &BytesRead, NULL);
	CloseHandle(hFile);
	if (!b || BytesRead == 0)
	{
		MessageBox(m_hWnd, L"Failed to read file", szTitle, MB_OK);
		return FALSE;
	}

	UpdateDataList(&byteMemDat);

	//タイトルバーにファイル名を表示
	LPCWSTR name = wcsrchr(pwszFilePath, L'\\');
	name = name ? name + 1 : pwszFilePath;
	wcsncpy_s(g_loadedName, MAX_PATH, name, _TRUNCATE);
	SetStatus(NULL);
	return TRUE;
}

BOOL ReadFromFile()
{
	IFileOpenDialog* pDlg = NULL;
	COMDLG_FILTERSPEC FileTypes[] = {
		{ L"PS2 MemoryCard files", L"*.ps2" },
		{ L"All files", L"*.*" }
	};

	if (!ShowFileDialog((IFileDialog**)&pDlg, FileTypes, _countof(FileTypes), FALSE))
	{
		return FALSE;
	}

	LPOLESTR pwszFilePath = NULL;
	BOOL res = FALSE;
	if (GetFilePathFromDialog(pDlg, &pwszFilePath))
	{
		res = LoadImageFile(pwszFilePath);
		CoTaskMemFree(pwszFilePath);
	}
	pDlg->Release();
	return res;
}

//PS2メモリーカードから読み込む。
BOOL ReadFromCard()
{
	BOOL res = TRUE;
	int r;
	int pagesize, blocksize, cardsize, cardflags;

	SetStatus(_T("Connecting to adapter..."));
	r = usbd_attach_device(0, 0);
	if (r)
	{
		//アダプタが見つからない場合は中止し、理由を表示する
		MessageBox(m_hWnd, _T("Could not connect to the USB memory card adapter.\nCheck it is plugged in and uses the WinUSB driver."), szTitle, MB_OK);
		usbd_detach_device();
		SetStatus(NULL);
		return FALSE;
	}
	SetStatus(_T("Detecting card..."));
	r = mcio_init();

	//未フォーマット/破損カードも読めるように、ファイルシステムを必要としない関数を使う
	r = mcio_mcGetRawInfo(&pagesize, &blocksize, &cardsize, &cardflags);
	SetStatus(NULL);

	if (!r)
	{
		int pages = cardsize / pagesize;
		int eccsize = pagesize >> 5;
		//プログレスバー更新
		SetProgressBar(pages);

		//128MB以上だったら読まない
		if (((unsigned long long)pages * ((unsigned long long)pagesize + eccsize)) > sizeof(byteMemDat))
		{
			res = FALSE;
			TCHAR strBuf[128];
			if (LoadString(hInst, IDS_NOTSUPPORTOVER8MB, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
			{
				MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
			}
		}
		else
		{
			ZeroMemory(&byteMemDat, sizeof(byteMemDat));	//前回のデータをクリア
			for (int i = 0; i < pages; i++)
			{
				byte* pagebuf = &(byteMemDat.Byte[i * (pagesize + eccsize)]);
				byte* eccbuf = pagebuf + pagesize;

				int r = mcio_mcReadPageWithEcc(i, pagebuf, eccbuf);
				if (r)
				{
					res = FALSE;
					TCHAR strBuf[128];
					if (LoadString(hInst, IDS_ERROR_READPAGE, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
					{
						TCHAR strBuf2[128];
						_stprintf_s(strBuf2, sizeof(strBuf2) / sizeof(strBuf2[0]), strBuf, i);
						MessageBox(m_hWnd, strBuf2, szTitle, MB_OK);
					}
					break;
				}
				SetProgressBarPos(i);
			}

			UpdateDataList(&byteMemDat);
			if (res)
			{
				TCHAR strBuf[128];
				if (LoadString(hInst, IDS_READ_FINISH, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
				{
					MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
				}
			}
		}
	}
	else
	{
		TCHAR strBuf[128];
		TCHAR strBuf2[512];
		if (LoadString(hInst, IDS_ERROR_CARDINFO, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
		{
			//各ステップの結果を表示して、どこで失敗しているか分かるようにする
			char diag[256] = { 0 };
			mcio_mcDiagnose(diag, sizeof(diag));
			CA2T tdiag(diag);
			_stprintf_s(strBuf2, sizeof(strBuf2) / sizeof(strBuf2[0]), _T("%s (code %d)\nThe adapter was found, but the memory card did not respond.\n\n%s"), strBuf, r, (LPCTSTR)tdiag);
			MessageBox(m_hWnd, strBuf2, szTitle, MB_OK);
		}
	}
	r = usbd_detach_device();

	return res;
}

BOOL WriteToFile()
{
	IFileSaveDialog* pDlg = NULL;
	COMDLG_FILTERSPEC FileTypes[] = {
		{ L"PS2 MemoryCard files", L"*.ps2" },
		{ L"All files", L"*.*" }
	};

	if (!ShowFileDialog((IFileDialog**)&pDlg, FileTypes, _countof(FileTypes), TRUE))
	{
		return FALSE;
	}

	LPOLESTR pwszFilePath = NULL;
	if (GetFilePathFromDialog(pDlg, &pwszFilePath))
	{
		HANDLE hFile = CreateFile(pwszFilePath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
		if (hFile != INVALID_HANDLE_VALUE)
		{
			if (byteMemDat.Superblock.clusters_per_card > 0 && byteMemDat.Superblock.pages_per_cluster > 0 && byteMemDat.Superblock.pages_per_block > 0)
			{
				int srcpages = byteMemDat.Superblock.clusters_per_card * byteMemDat.Superblock.pages_per_cluster;	//カード全体のページ数
				int srcblocks = srcpages / byteMemDat.Superblock.pages_per_block;	//カード全体のブロック数

				int srcpagesize = (byteMemDat.Superblock.page_len + (byteMemDat.Superblock.page_len >> 5));	//ページサイズは512+16
				int srcblocksize = srcpagesize * byteMemDat.Superblock.pages_per_block;	//ブロックサイズはpagesize*pages_per_block
				int srccardsize = srcblocksize * srcblocks;

				//イメージファイルが128MB以上だったら書かない
				if (srccardsize <= sizeof(byteMemDat))
				{
					DWORD BytesWrite;
					BOOL b = WriteFile(hFile, &(byteMemDat.Byte), srccardsize, &BytesWrite, NULL);
					if (b && BytesWrite > 0)
					{
						CloseHandle(hFile);
					}
					else
					{
						MessageBox(m_hWnd, L"Failed to write file", szTitle, MB_OK);
						CloseHandle(hFile);
					}
				}
				else
				{
					TCHAR strBuf[128];
					LoadString(hInst, IDS_NOTSUPPORTOVER8MB, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));

					MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
					CloseHandle(hFile);
				}
			}
			else
			{
				CloseHandle(hFile);
			}
		}
		else {
			MessageBox(m_hWnd, L"Failed to open file for writing", szTitle, MB_OK);
		}
		CoTaskMemFree(pwszFilePath);
	}
	pDlg->Release();
	return TRUE;
}

//残り時間の目安 (" - about 12 min left")。段階の開始時に start=TRUE で呼ぶ
static void TimeLeft(TCHAR *out, size_t outLen, int done, int total, BOOL start)
{
	static ULONGLONG t0 = 0;
	static int done0 = 0;
	out[0] = 0;
	if (start || t0 == 0)
	{
		t0 = GetTickCount64();
		done0 = done;
		return;
	}
	ULONGLONG el = GetTickCount64() - t0;
	int did = done - done0;
	if (did <= 0 || el < 5000 || done >= total)
		return;
	ULONGLONG left = el * (ULONGLONG)(total - done) / (ULONGLONG)did / 1000;	//秒
	if (left >= 90)
		_stprintf_s(out, outLen, _T(" - about %d min left"), (int)((left + 30) / 60));
	else
		_tcscpy_s(out, outLen, _T(" - less than 2 min left"));
}

//PS2メモリーカードをフォーマットする(Memory Card Annihilatorの「Format」に相当)
static int g_fmtLastStage = 0;
static void FormatProgress(int stage, int done, int total)
{
	BOOL newStage = (stage != g_fmtLastStage || done <= 1);
	if (newStage)
	{
		SetProgressBar(total);
		g_fmtLastStage = stage;
	}
	SetProgressBarPos(done);
	TCHAR status[160], left[48];
	TimeLeft(left, sizeof(left) / sizeof(left[0]), done, total, newStage);
	if (stage == 1)
		_stprintf_s(status, sizeof(status) / sizeof(status[0]), _T("Testing block %d of %d%s"), done, total, left);
	else if (stage == 3)
		_stprintf_s(status, sizeof(status) / sizeof(status[0]), _T("Checking the card's real size: block %d of %d..."), done, total);
	else
		_tcscpy_s(status, sizeof(status) / sizeof(status[0]), _T("Writing the file system..."));
	SetStatus(status);
}

BOOL FormatCard()
{
	if (MessageBox(m_hWnd,
		_T("Format the memory card in the adapter?\n\n")
		_T("Everything on the card will be erased. This cannot be undone."),
		szTitle, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK)
	{
		return FALSE;
	}
	int answer = MessageBox(m_hWnd,
		_T("Test every block of the card for damage first?\n\n")
		_T("Yes - Full format: tests every block, finds damaged areas and keeps saves off them. ")
		_T("Do this once for a new, used or second-hand card. It is slow: an hour or more for a 128MB card.\n\n")
		_T("No - Quick format: takes a minute or so. It keeps every damaged area an earlier full format found, ")
		_T("so once a card has had one full format, a quick format is all it needs from then on."),
		szTitle, MB_YESNOCANCEL | MB_ICONQUESTION);
	if (answer == IDCANCEL)
	{
		return FALSE;
	}
	BOOL fullTest = (answer == IDYES);

	SetStatus(_T("Connecting to adapter..."));
	if (usbd_attach_device(0, 0))
	{
		MessageBox(m_hWnd, _T("Could not connect to the USB memory card adapter.\nCheck it is plugged in and uses the WinUSB driver."), szTitle, MB_OK);
		usbd_detach_device();
		SetStatus(NULL);
		return FALSE;
	}
	SetStatus(_T("Detecting card..."));
	mcio_init();	//未フォーマットのカードではエラーを返すが問題ない

	g_fmtLastStage = 0;
	SetProgressBar(1);
	SetProgressBarPos(0);
	int bad[32] = { 0 };
	int nbad = 0;
	int r = mcio_mcFormatCard(fullTest ? 1 : 0, FormatProgress, bad, &nbad);

	//結果表示用にカードの容量を取得
	int pagesize = 0, blocksize = 0, cardsize = 0, cardflags = 0;
	mcio_mcGetRawInfo(&pagesize, &blocksize, &cardsize, &cardflags);	//成功時も失敗時も、カードが申告する容量を取得
	usbd_detach_device();
	SetStatus(NULL);

	TCHAR badText[400] = { 0 };
	for (int i = 0; i < nbad && i < 32; i++)
	{
		TCHAR one[16];
		_stprintf_s(one, sizeof(one) / sizeof(one[0]), i == 0 ? _T("%d") : _T(", %d"), bad[i]);
		_tcscat_s(badText, sizeof(badText) / sizeof(badText[0]), one);
	}
	if (nbad > 32)
	{
		TCHAR more[48];
		_stprintf_s(more, sizeof(more) / sizeof(more[0]), _T(" and %d more"), nbad - 32);
		_tcscat_s(badText, sizeof(badText) / sizeof(badText[0]), more);
	}
	int fmtBlocks = 0, fmtLimit = 0, fmtReal = 0;
	mcio_mcFormatInfo(&fmtBlocks, &fmtLimit, &fmtReal);

	TCHAR msg[1024];
	if (r == 0)
	{
		SetProgressBarPos(0x7fffffff);
		if (nbad == 0)
		{
			_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
				_T("Format finished.\n\nThe %d MB card is formatted and ready to use.%s"),
				cardsize / (1024 * 1024),
				fullTest ? _T("\nNo damaged blocks were found.") : _T(""));
		}
		else
		{
			_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
				_T("Format finished.\n\nThe %d MB card is formatted and ready to use.\n\n")
				_T("%d damaged block(s) %s: %s.\nSaves will never be stored there, so the card has slightly less free space.\n\n")
				_T("Don't use 'to Card' on this card: restoring a whole card image replaces this list of damaged blocks. ")
				_T("Use 'Add Saves to Card' instead, which keeps saves off the damaged blocks."),
				cardsize / (1024 * 1024), nbad, fullTest ? _T("were found and recorded") : _T("recorded by an earlier format are kept"), badText);
		}
		MessageBox(m_hWnd, msg, szTitle, MB_OK | MB_ICONINFORMATION);
		return TRUE;
	}

	if (r == MCIO_FMT_TOO_MANY_BAD)
	{
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("The card was NOT formatted.\n\nMore than %d of its %d blocks are damaged (%s). ")
			_T("Memory chips can have up to about 2%% bad blocks; this card has more than that, so it isn't reliable enough to use."),
			fmtLimit, fmtBlocks, badText);
	}
	else if (r == MCIO_FMT_FAKE_SIZE)
	{
		int claimed = cardsize > 0 ? cardsize / (1024 * 1024) : 0;
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("The card was NOT formatted.\n\nThis card isn't really as big as it claims. ")
			_T("It only has %d blocks: writing past that wraps around and overwrites the start of the card, ")
			_T("so saves would be lost if it were formatted at its claimed size of %d blocks.\n\n")
			_T("It behaves like a %d MB card."),
			fmtReal, fmtBlocks, fmtBlocks > 0 && claimed > 0 ? (int)((long long)claimed * fmtReal / fmtBlocks) : 0);
	}
	else if (r == MCIO_FMT_BLOCK0_BAD)
	{
		_tcscpy_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("The card was NOT formatted.\n\nBlock 0 is damaged. That is where every PS2 memory card keeps its main header, ")
			_T("so this card can't be used."));
	}
	else if (r == MCIO_FMT_BAD_GEOMETRY)
	{
		_tcscpy_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("The card was NOT formatted.\n\nThe card reported a size or layout this tool doesn't recognise as a PS2 memory card. ")
			_T("Is it a PS1 card?"));
	}
	else
	{
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("Formatting failed (code %d).\n\nThe adapter lost contact with the card, or the card stopped responding. ")
			_T("Reconnect the adapter, reinsert the card and try again. The card may now show as unformatted until it is formatted successfully."), r);
	}
	MessageBox(m_hWnd, msg, szTitle, MB_OK | MB_ICONERROR);
	return FALSE;
}

//読み込んだイメージのセーブを1つずつカードにコピーする(既存のセーブは残す)
static void AddSavesProgress(int stage, int done, int total, const char *name)
{
	static int lastStage = 0;
	BOOL newStage = (stage != lastStage || done == 0);
	if (newStage)
	{
		SetProgressBar(total > 0 ? total : 1);
		lastStage = stage;
	}
	SetProgressBarPos(done);
	TCHAR status[200], left[48];
	TimeLeft(left, sizeof(left) / sizeof(left[0]), done, total, newStage);
	if (stage == 1)
	{
		CA2T tname(name, 932);
		_stprintf_s(status, sizeof(status) / sizeof(status[0]), _T("Preparing save %d of %d: %s"), done + 1 > total ? total : done + 1, total, (LPCTSTR)tname);
	}
	else
	{
		_stprintf_s(status, sizeof(status) / sizeof(status[0]), _T("Writing to card: block %d of %d%s - don't unplug"), done, total, left);
	}
	SetStatus(status);
}

static void AppendNames(TCHAR *out, size_t outLen, struct mcio_copy_result *res, int n, int status)
{
	int shown = 0, total = 0;
	for (int i = 0; i < n; i++)
	{
		if (res[i].status != status)
			continue;
		total++;
		if (shown < 8)
		{
			CA2T tname(res[i].name, 932);
			_tcscat_s(out, outLen, _T("\n    "));
			_tcscat_s(out, outLen, tname);
			shown++;
		}
	}
	if (total > shown)
	{
		TCHAR more[64];
		_stprintf_s(more, sizeof(more) / sizeof(more[0]), _T("\n    ...and %d more"), total - shown);
		_tcscat_s(out, outLen, more);
	}
}

BOOL AddSavesToCard()
{
	//イメージが読み込まれているか確認
	static char names[4096][33];
	int nsaves = mcio_imgListSaves(byteMemDat.Byte, sizeof(byteMemDat), names, 4096);
	if (nsaves <= 0)
	{
		MessageBox(m_hWnd,
			nsaves == 0 ? _T("The loaded card image has no saves on it.")
			            : _T("Open a .ps2 card image first, with 'from File' (or by double-clicking the file), then click 'Add Saves to Card'."),
			szTitle, MB_OK | MB_ICONINFORMATION);
		return FALSE;
	}

	TCHAR ask[512];
	_stprintf_s(ask, sizeof(ask) / sizeof(ask[0]),
		_T("Add the %d save(s) from %s to the memory card in the adapter?\n\n")
		_T("Saves already on the card are kept. A save that is already on the card (same name) is skipped. ")
		_T("Saves are never put on damaged blocks.\n\nThe card must be formatted."),
		nsaves, g_loadedName[0] ? g_loadedName : _T("the loaded image"));
	if (MessageBox(m_hWnd, ask, szTitle, MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
	{
		return FALSE;
	}

	SetStatus(_T("Connecting to adapter..."));
	if (usbd_attach_device(0, 0))
	{
		MessageBox(m_hWnd, _T("Could not connect to the USB memory card adapter.\nCheck it is plugged in and uses the WinUSB driver."), szTitle, MB_OK);
		usbd_detach_device();
		SetStatus(NULL);
		return FALSE;
	}
	SetStatus(_T("Reading card..."));
	mcio_init();

	struct mcio_copy_result *res = (struct mcio_copy_result *)calloc(4096, sizeof(struct mcio_copy_result));
	if (!res)
	{
		usbd_detach_device();
		SetStatus(NULL);
		return FALSE;
	}
	int failedBlock = -1;
	int r = mcio_mcCopySavesToCard(byteMemDat.Byte, sizeof(byteMemDat), AddSavesProgress, res, 4096, &failedBlock);
	usbd_detach_device();
	SetStatus(NULL);

	static TCHAR msg[4096];
	msg[0] = 0;
	BOOL ok = FALSE;
	if (r == MCIO_COPY_NOT_FORMATTED)
	{
		_tcscpy_s(msg, sizeof(msg) / sizeof(msg[0]), _T("The memory card isn't formatted (or couldn't be read).\n\nUse 'Format Card' first, then try again. Nothing was written."));
	}
	else if (r == MCIO_COPY_BAD_IMAGE)
	{
		_tcscpy_s(msg, sizeof(msg) / sizeof(msg[0]), _T("The loaded card image couldn't be read. Nothing was written."));
	}
	else if (r == MCIO_COPY_READ_ERROR)
	{
		_tcscpy_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("Part of the memory card couldn't be read reliably, so nothing was written to it.\n\n")
			_T("Reconnect the adapter, reinsert the card and try again."));
	}
	else if (r == MCIO_COPY_WRITE_ERROR)
	{
		char detail[640] = { 0 };
		mcio_mcLastCopyProblem(detail, sizeof(detail));
		CA2T tdetail(detail);
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("Writing to the memory card failed at block %d.\n\nDetails: %s\n\n")
			_T("The card was kept in a usable state: the saves that were already on it are safe, and the new saves were either added or not added at all. ")
			_T("Reinsert the card and try again (if a block write was interrupted, it is finished automatically the next time the card is read).\n\n")
			_T("If it keeps failing at the same block, run a full 'Format Card' to check the card for damage."),
			failedBlock, (LPCTSTR)tdetail);
	}
	else if (r < 0)
	{
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]),
			_T("The adapter couldn't talk to the memory card (code %d). Nothing was written.\n\nReconnect the adapter, reinsert the card and try again."), r);
	}
	else
	{
		int count[6] = { 0 };
		for (int i = 0; i < r && i < 4096; i++)
			if (res[i].status >= 0 && res[i].status < 6)
				count[res[i].status]++;
		ok = (count[MCIO_COPY_FAILED] == 0 && count[MCIO_COPY_FAILED_SOURCE] == 0);
		_stprintf_s(msg, sizeof(msg) / sizeof(msg[0]), _T("Added %d save(s) to the memory card, and checked them."), count[MCIO_COPY_DONE]);
		if (count[MCIO_COPY_ALREADY_THERE])
		{
			TCHAR line[128];
			_stprintf_s(line, sizeof(line) / sizeof(line[0]), _T("\n\n%d already on the card (skipped):"), count[MCIO_COPY_ALREADY_THERE]);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), line);
			AppendNames(msg, sizeof(msg) / sizeof(msg[0]), res, r, MCIO_COPY_ALREADY_THERE);
		}
		if (count[MCIO_COPY_NO_ROOM])
		{
			TCHAR line[128];
			_stprintf_s(line, sizeof(line) / sizeof(line[0]), _T("\n\n%d didn't fit (the card is full):"), count[MCIO_COPY_NO_ROOM]);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), line);
			AppendNames(msg, sizeof(msg) / sizeof(msg[0]), res, r, MCIO_COPY_NO_ROOM);
		}
		if (count[MCIO_COPY_FAILED_SOURCE])
		{
			TCHAR line[128];
			_stprintf_s(line, sizeof(line) / sizeof(line[0]), _T("\n\n%d are damaged in the .ps2 file and were skipped:"), count[MCIO_COPY_FAILED_SOURCE]);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), line);
			AppendNames(msg, sizeof(msg) / sizeof(msg[0]), res, r, MCIO_COPY_FAILED_SOURCE);
		}
		if (count[MCIO_COPY_UNSUPPORTED])
		{
			TCHAR line[128];
			_stprintf_s(line, sizeof(line) / sizeof(line[0]), _T("\n\n%d have an unusual layout and were skipped:"), count[MCIO_COPY_UNSUPPORTED]);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), line);
			AppendNames(msg, sizeof(msg) / sizeof(msg[0]), res, r, MCIO_COPY_UNSUPPORTED);
		}
		if (count[MCIO_COPY_FAILED])
		{
			TCHAR line[128];
			_stprintf_s(line, sizeof(line) / sizeof(line[0]), _T("\n\n%d couldn't be copied:"), count[MCIO_COPY_FAILED]);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), line);
			AppendNames(msg, sizeof(msg) / sizeof(msg[0]), res, r, MCIO_COPY_FAILED);
		}
	}
	{
		//書き込み中に必要だった回復処理(トラブルシューティング用)
		char note[256] = { 0 };
		if (r >= 0 && mcio_mcLastCopyNote(note, sizeof(note)))
		{
			CA2T tnote(note);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), _T("\n\n(For troubleshooting: "));
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), tnote);
			_tcscat_s(msg, sizeof(msg) / sizeof(msg[0]), _T(")"));
		}
	}
	free(res);
	SetProgressBarPos(0);
	MessageBox(m_hWnd, msg, szTitle, MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
	return ok;
}

//メモリーカードに書き込む。
//イメージ内のクラスタからuint32を読む(クラスタは複数ページにまたがる)
static BOOL ReadClusterU32(uint32_t cluster, uint32_t offset, uint32_t* out)
{
	MC2* sb = &byteMemDat.Superblock;
	uint32_t pl = sb->page_len;
	uint32_t stride = pl + (pl >> 5);
	if (cluster >= sb->clusters_per_card || offset + 4 > pl * sb->pages_per_cluster)
	{
		return FALSE;
	}
	uint64_t page = (uint64_t)cluster * sb->pages_per_cluster + offset / pl;
	uint64_t pos = page * stride + (offset % pl);
	if (pos + 4 > sizeof(byteMemDat))
	{
		return FALSE;
	}
	memcpy(out, &byteMemDat.Byte[pos], 4);
	return TRUE;
}

//FATエントリを読む(rはalloc_offsetからの相対クラスタ番号)
static BOOL ReadFatEntry(uint32_t r, uint32_t* entry)
{
	MC2* sb = &byteMemDat.Superblock;
	uint32_t perCluster = (sb->page_len * sb->pages_per_cluster) / 4;	//1クラスタ内のエントリ数(通常256)
	if (perCluster == 0)
	{
		return FALSE;
	}
	uint32_t fatIndex = r / perCluster;
	uint32_t indIndex = fatIndex / perCluster;
	if (indIndex >= 32)
	{
		return FALSE;
	}
	uint32_t fatCluster;
	uint32_t ifc = sb->ifc_list[indIndex];
	if (ifc == 0xFFFFFFFF)
	{
		*entry = 0x7FFFFFFF;	//FATが存在しない範囲 = 割り当て不可 = 空き
		return TRUE;
	}
	if (!ReadClusterU32(ifc, (fatIndex % perCluster) * 4, &fatCluster))
	{
		return FALSE;
	}
	if (fatCluster == 0xFFFFFFFF)
	{
		*entry = 0x7FFFFFFF;	//FATクラスタが無い範囲 = 空き
		return TRUE;
	}
	return ReadClusterU32(fatCluster, (r % perCluster) * 4, entry);
}

static BOOL IsErasedPage(const byte* p, uint32_t len)
{
	byte first = p[0];
	if (first != 0xFF && first != 0x00)
	{
		return FALSE;
	}
	for (uint32_t i = 1; i < len; i++)
	{
		if (p[i] != first)
		{
			return FALSE;
		}
	}
	return TRUE;
}

//イメージ内のクラスタが未使用(全ページ消去状態)か
static BOOL IsClusterBlank(uint32_t cluster)
{
	MC2* sb = &byteMemDat.Superblock;
	uint32_t pl = sb->page_len;
	uint32_t stride = pl + (pl >> 5);
	for (uint32_t k = 0; k < sb->pages_per_cluster; k++)
	{
		uint64_t pos = ((uint64_t)cluster * sb->pages_per_cluster + k) * stride;
		if (pos + stride > sizeof(byteMemDat) || !IsErasedPage(&byteMemDat.Byte[pos], stride))
		{
			return FALSE;
		}
	}
	return TRUE;
}

//イメージのブロック構成(1ブロックのページ数)を書き込み先カードに合わせて変換する。
//PS2がそのカードをフォーマットした場合と同じ構成にする:
//スーパーブロックのpages_per_block/バックアップブロック/alloc_end/card_flagsを更新し、
//新しいバックアップ領域を消去状態にし、全ページのECCを再計算する。
static BOOL ConvertImageBlockLayout(int newppb, int newflags, TCHAR* err, size_t errlen)
{
	MC2* sb = &byteMemDat.Superblock;
	uint32_t ppc = sb->pages_per_cluster;
	uint32_t pl = sb->page_len;
	uint32_t oldppb = sb->pages_per_block;
	if (ppc == 0 || pl == 0 || oldppb == 0 || newppb <= 0 || (newppb % ppc) != 0)
	{
		_stprintf_s(err, errlen, _T("Cannot convert: the image has an unexpected layout."));
		return FALSE;
	}
	uint32_t stride = pl + (pl >> 5);
	uint32_t totalpages = sb->clusters_per_card * ppc;
	if ((totalpages % newppb) != 0 || (uint64_t)totalpages * stride > sizeof(byteMemDat))
	{
		_stprintf_s(err, errlen, _T("Cannot convert: card size is not a whole number of %d-page blocks."), newppb);
		return FALSE;
	}
	uint32_t newblocks = totalpages / newppb;
	if (newblocks < 3)
	{
		_stprintf_s(err, errlen, _T("Cannot convert: too few blocks."));
		return FALSE;
	}
	uint32_t newb1 = newblocks - 1;
	uint32_t newb2 = newblocks - 2;
	uint32_t newstart = (newb2 * newppb) / ppc;	//新しいバックアップ領域の先頭クラスタ(絶対)
	if (newstart <= sb->alloc_offset)
	{
		_stprintf_s(err, errlen, _T("Cannot convert: invalid allocation area."));
		return FALSE;
	}
	uint32_t newend = newstart - sb->alloc_offset;
	uint32_t oldend = sb->alloc_end;

	//バックアップ領域になるクラスタにセーブデータが無いことを確認
	for (uint32_t r = newend; r < oldend; r++)
	{
		uint32_t entry;
		if (!ReadFatEntry(r, &entry))
		{
			//FATが読めなくても、そのクラスタが未使用(消去状態)なら問題ない
			if (IsClusterBlank(sb->alloc_offset + r))
			{
				continue;
			}
			_stprintf_s(err, errlen,
				_T("Cannot convert: could not read the image's file table (FAT).\n\n")
				_T("entry=%u alloc_offset=%u alloc_end=%u clusters=%u ifc0=%u ifc1=%u"),
				r, sb->alloc_offset, sb->alloc_end, sb->clusters_per_card, sb->ifc_list[0], sb->ifc_list[1]);
			return FALSE;
		}
		if (entry & 0x80000000)
		{
			_stprintf_s(err, errlen, _T("Cannot convert: save data is stored in the last %u KB of the card image,\nwhich this card needs for its backup area.\nDelete or move a save in PCSX2 to free space, then try again."),
				(unsigned)((oldend - newend) * pl * ppc / 1024));
			return FALSE;
		}
	}

	//スーパーブロック更新
	sb->pages_per_block = (uint16_t)newppb;
	sb->backup_block1 = newb1;
	sb->backup_block2 = newb2;
	if (newend < oldend)
	{
		sb->alloc_end = newend;
	}
	for (int i = 0; i < 32; i++)
	{
		if (sb->bad_block_list[i] != 0xFFFFFFFF)
		{
			sb->bad_block_list[i] = (uint32_t)(((uint64_t)sb->bad_block_list[i] * oldppb) / newppb);
		}
	}
	sb->card_flags = (byte)newflags;

	//ページごとの処理: 新バックアップ領域と未使用ページは消去状態、それ以外はECC再計算
	byte eraseByte = (newflags & 0x10) ? 0x00 : 0xFF;
	uint32_t backupFirstPage = newb2 * newppb;
	for (uint32_t pg = 0; pg < totalpages; pg++)
	{
		byte* d = &byteMemDat.Byte[(uint64_t)pg * stride];
		if (pg >= backupFirstPage || IsErasedPage(d, stride))
		{
			memset(d, eraseByte, stride);
			continue;
		}
		mcio_mcCalcPageEcc(d, d + pl, (int)pl);
	}
	return TRUE;
}

BOOL WriteToCard()
{
	//確認メッセージ
	TCHAR msg[255];
	if (LoadString(hInst, IDS_WRITE_CARD, msg, sizeof(msg) / sizeof(msg[0])))
	{
		if (MessageBox(m_hWnd, msg, szTitle, MB_OKCANCEL | MB_ICONEXCLAMATION) != IDOK)
		{
			return FALSE;
		}
	}
	else
	{
		return FALSE;
	}

	//ブロック毎のページ数が0だったら書き込まない
	if (byteMemDat.Superblock.pages_per_block == 0)
	{
		if (LoadString(hInst, IDS_CANNOT_WRITE, msg, sizeof(msg) / sizeof(msg[0])))
		{
			MessageBox(m_hWnd, msg, szTitle, MB_OK | MB_ICONEXCLAMATION);
		}
		return FALSE;
	}

	int r;
	BOOL res = TRUE;
	//メモリーカードアダプタ接続
	r = usbd_attach_device(0, 0);

	if (!r)
	{
		TCHAR strBuf[512] = { 0 };	//メッセージ表示用

		mcio_init();	//返り値は無視

		int srcpages = byteMemDat.Superblock.clusters_per_card * byteMemDat.Superblock.pages_per_cluster;	//カード全体のページ数
		int srcblocks = srcpages / byteMemDat.Superblock.pages_per_block;	//カード全体のブロック数

		//プログレスバー更新
		SetProgressBar(srcblocks);

		int srcpagesize = (byteMemDat.Superblock.page_len + (byteMemDat.Superblock.page_len >> 5));	//ページサイズは512+16
		int srcblocksize = srcpagesize * byteMemDat.Superblock.pages_per_block;	//ブロックサイズはpagesize*pages_per_block
		int srccardsize = srcblocksize * srcblocks;

		//イメージファイルが128MB以上だったら書かない
		if (srccardsize <= sizeof(byteMemDat))
		{
			//書き込む先のカード情報取得
			int dstpagesize, dstblocksize, dstcardsize, dstcardflags;
			r = mcio_mcGetRawInfo(&dstpagesize, &dstblocksize, &dstcardsize, &dstcardflags);

			//サイズは同じでブロックのページ数だけ違う場合は、カードに合わせて変換するか確認
			if (!r && (byteMemDat.Superblock.page_len * srcpages) == dstcardsize
				&& dstpagesize == byteMemDat.Superblock.page_len
				&& dstblocksize != byteMemDat.Superblock.pages_per_block)
			{
				TCHAR ask[512];
				_stprintf_s(ask, sizeof(ask) / sizeof(ask[0]),
					_T("This card uses %d-page blocks, but the image uses %d-page blocks.\n\n")
					_T("Convert the image to match the card before writing?\n")
					_T("(Your .ps2 file on disk is not changed. Use 'to File' afterwards if you want to save the converted copy.)"),
					dstblocksize, (int)byteMemDat.Superblock.pages_per_block);
				if (MessageBox(m_hWnd, ask, szTitle, MB_YESNO | MB_ICONQUESTION) == IDYES)
				{
					SetStatus(_T("Converting image..."));
					if (ConvertImageBlockLayout(dstblocksize, dstcardflags, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
					{
						srcblocks = srcpages / byteMemDat.Superblock.pages_per_block;
						srcblocksize = srcpagesize * byteMemDat.Superblock.pages_per_block;
						srccardsize = srcblocksize * srcblocks;
						SetProgressBar(srcblocks);
					}
					else
					{
						res = FALSE;	//strBufに理由が入っている
					}
					SetStatus(NULL);
				}
			}

			if (!r && res)
			{
				//イメージファイルのページサイズ(ecc抜き)*ページ数と書き込み先サイズが合わなかったら書かない
				if ((byteMemDat.Superblock.page_len * srcpages) == dstcardsize
					&& dstpagesize == byteMemDat.Superblock.page_len
					&& dstblocksize == byteMemDat.Superblock.pages_per_block)	//ページ/ブロック構成も一致すること
				{
					//書き込み処理
					uint8_t** pagebufarray = (uint8_t**)malloc(sizeof(uint8_t*) * byteMemDat.Superblock.pages_per_block);	//バッファ配列
					uint8_t** eccbufarray = (uint8_t**)malloc(sizeof(uint8_t*) * byteMemDat.Superblock.pages_per_block);	//バッファ配列
					if (pagebufarray && eccbufarray)
					{
						for (int i = 0; i < srcblocks; i++)
						{
							for (int p = 0; p < byteMemDat.Superblock.pages_per_block; p++)
							{
								pagebufarray[p] = &(byteMemDat.Byte[(i * srcblocksize) + p * srcpagesize]);	//ページバッファ
								eccbufarray[p] = &(byteMemDat.Byte[(i * srcblocksize) + (p * srcpagesize) + byteMemDat.Superblock.page_len]);	//ECCバッファはページデータに続いた場所にある
							}

							//書き込みはブロック単位。書き込み後に読み戻して検証し、失敗したら1回だけ再試行
							int r = 0;
							BOOL verified = FALSE;
							for (int attempt = 0; attempt < 2 && !verified; attempt++)
							{
								r = mcio_mcWriteBlock(i, pagebufarray, eccbufarray);
								if (r)
								{
									continue;
								}
								verified = TRUE;
								for (int p = 0; p < byteMemDat.Superblock.pages_per_block; p++)
								{
									static uint8_t verifypage[1024];
									static uint8_t verifyecc[64];
									int pagenum = i * byteMemDat.Superblock.pages_per_block + p;
									//ECC訂正なしで、カードに記録された生データを読んで比較する
									if (mcio_mcReadPageRaw(pagenum, verifypage, verifyecc) != 0
										|| memcmp(verifypage, pagebufarray[p], byteMemDat.Superblock.page_len) != 0)
									{
										verified = FALSE;
										break;
									}
								}
							}
							if (!r && !verified)
							{
								res = FALSE;
								_stprintf_s(strBuf, sizeof(strBuf) / sizeof(strBuf[0]),
									_T("Verify failed at block %d of %d.\nThe data read back from the card did not match the file."), i, srcblocks);
								break;
							}
							if (r)
							{
								//失敗したときの処理
								res = FALSE;
								TCHAR strBuf2[128];
								if (LoadString(hInst, IDS_ERROR_WRITEBLOCK, strBuf2, sizeof(strBuf2) / sizeof(strBuf2[0])))
								{
									_stprintf_s(strBuf, sizeof(strBuf) / sizeof(strBuf[0]), strBuf2, i);
								}
								break;
							}
							SetProgressBarPos(i);
						}
						//後処理
						free(pagebufarray);
						free(eccbufarray);
					}
					else
					{
						res = FALSE;
						LoadString(hInst, IDS_ERROR_ALLOCATEMEMORY, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));
					}
				}
				else
				{
					res = FALSE;
					//どこが合わないのか分かるように、ファイルとカードの値を表示
					_stprintf_s(strBuf, sizeof(strBuf) / sizeof(strBuf[0]),
						_T("Not Match CardSize between ImageFile and Memory Card.\n\n")
						_T("File: %d bytes, page %d bytes, block %d pages\n")
						_T("Card: %d bytes, page %d bytes, block %d pages, flags 0x%02X"),
						(int)(byteMemDat.Superblock.page_len * srcpages), (int)byteMemDat.Superblock.page_len, (int)byteMemDat.Superblock.pages_per_block,
						dstcardsize, dstpagesize, dstblocksize, dstcardflags);
				}
			}
			else if (r)
			{
				res = FALSE;
				LoadString(hInst, IDS_ERROR_TARGETCARDSIZE, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));
			}
			//r == 0 && !res の場合は変換失敗。理由は既にstrBufに入っている
		}
		else
		{
			res = FALSE;
			LoadString(hInst, IDS_NOTSUPPORTOVER8MB, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));
		}
		if (res)
		{
			//成功時のメッセージ
			LoadString(hInst, IDS_WRITE_FINISH, strBuf, sizeof(strBuf) / sizeof(strBuf[0]));
		}
		MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
	}
	else
	{
		TCHAR strBuf[128];
		if (LoadString(hInst, IDS_ERROR_DEVICE_ATTACH, strBuf, sizeof(strBuf) / sizeof(strBuf[0])))
		{
			MessageBox(m_hWnd, strBuf, szTitle, MB_OK);
		}
	}
	r = usbd_detach_device();
	return res;
}

BOOL SetupWinUsb(DEVICE_DATA* deviceData)
{
	HRESULT               hr;
	USB_DEVICE_DESCRIPTOR deviceDesc = {};
	BOOL                  bResult;
	BOOL                  noDevice;
	ULONG                 lengthReceived;
	USB_INTERFACE_DESCRIPTOR interfaceDesc;
	TCHAR strBuf[128];	//作業用バッファ

	//
	// Find a device connected to the system that has WinUSB installed using our
	// INF
	//
	hr = OpenDevice(deviceData, &noDevice);

	if (FAILED(hr)) {

		if (noDevice) {

			MessageBox(m_hWnd, _T("Device not connected or driver not installed\n"), NULL, MB_OK);

		}
		else {

			MessageBox(m_hWnd, _T("Failed looking for device, HRESULT 0x%x\n"), NULL, MB_OK);
		}

		return FALSE;
	}

	//
	// Get device descriptor
	//
	bResult = WinUsb_GetDescriptor(deviceData->WinusbHandle,
		USB_DEVICE_DESCRIPTOR_TYPE,
		0,
		0,
		(PBYTE)&deviceDesc,
		sizeof(deviceDesc),
		&lengthReceived);

	if (FALSE == bResult || lengthReceived != sizeof(deviceDesc))
	{
		_stprintf_s(strBuf, sizeof(strBuf) / sizeof(strBuf[0]), _T("Error among LastError %d or lengthReceived %d\n"),
			FALSE == bResult ? GetLastError() : 0,
			lengthReceived);
		MessageBox(m_hWnd, strBuf, NULL, MB_OK);
		CloseDevice(deviceData);
		return FALSE;
	}

	//
	// Print a few parts of the device descriptor
	//
	//printf(_T("Device found: VID_%04X&PID_%04X; bcdUsb %04X\n"),
	//	deviceDesc.idVendor,
	//	deviceDesc.idProduct,
	//	deviceDesc.bcdUSB);

	//応答が無いときに永久に待たないよう、転送タイムアウトを設定(ミリ秒)
	ULONG pipeTimeout = 1000;
	WinUsb_SetPipePolicy(deviceData->WinusbHandle, 0x81, PIPE_TRANSFER_TIMEOUT, sizeof(pipeTimeout), &pipeTimeout);
	WinUsb_SetPipePolicy(deviceData->WinusbHandle, 0x02, PIPE_TRANSFER_TIMEOUT, sizeof(pipeTimeout), &pipeTimeout);

	//以下のパイプ列挙は情報取得のみ。結果で接続失敗扱いにしない(以前は正常なアダプタでも失敗になることがあった)
	WinUsb_QueryInterfaceSettings(deviceData->WinusbHandle, 0, &interfaceDesc);

	for (int i = 0; i < interfaceDesc.bNumEndpoints; i++)
	{
		WINUSB_PIPE_INFORMATION pipeInfo;
		BOOL bResult;
		ZeroMemory(&pipeInfo, sizeof(pipeInfo));

		//[3]
		bResult = WinUsb_QueryPipe(deviceData->WinusbHandle,
			0,
			(UCHAR)i,
			&pipeInfo);
		//[4]
		if (pipeInfo.PipeType == UsbdPipeTypeBulk &&
			USB_ENDPOINT_DIRECTION_IN(pipeInfo.PipeId))
		{
			int bulkInPipe;
			bulkInPipe = pipeInfo.PipeId;
		}
		else if (pipeInfo.PipeType == UsbdPipeTypeBulk &&
			USB_ENDPOINT_DIRECTION_OUT(pipeInfo.PipeId))
		{
			int bulkOutPipe;
			bulkOutPipe = pipeInfo.PipeId;
		}
		else if (pipeInfo.PipeType == UsbdPipeTypeInterrupt)
		{
			//devInfo.interruptPipe = pipeInfo.PipeId;
		}
		else
		{
			break;
		}
	}
	return TRUE;
}

//プログレスバーの設定
void SetProgressBar(int max)
{
	HWND hProg = GetDlgItem(m_hWnd, IDC_PROGRESS1);
	SendMessage(hProg, PBM_SETRANGE32, 0, max);	//32MB以上のカードはページ数が65535を超えるため32ビット版を使う
	SendMessage(hProg, PBM_SETSTEP, 1, 0);
}

//プログレスバーの位置を更新
void SetProgressBarPos(int pos)
{
	HWND hProg = GetDlgItem(m_hWnd, IDC_PROGRESS1);
	SendMessage(hProg, PBM_SETPOS, pos, 0);
	UpdateWindow(m_hWnd);
}

static void ProgressBar_Step()
{
	HWND hProg = GetDlgItem(m_hWnd, IDC_PROGRESS1);
	SendMessage(hProg, PBM_STEPIT, 0, 0);
	UpdateWindow(m_hWnd);
}

//ファイルから読んだ場合のファイルの情報表示
BOOL UpdateDataList(PS2MEMORYCARD* data)
{
	HWND hWnd = GetDlgItem(m_hWnd, IDC_LIST2);
	//リストクリア
	ListView_DeleteAllItems(hWnd);

	//クラスタごとにスキャン
	//32MB/64MBカードはクラスタ数が65536以上になるため、unsigned shortではループが終わらない
	uint32_t clustersize = (uint32_t)data->Superblock.pages_per_cluster * (data->Superblock.page_len + 16);	//16 is spea area
	if (clustersize == 0)
	{
		return FALSE;
	}
	uint32_t maxclusters = (uint32_t)(sizeof(data->Byte) / clustersize);	//バッファ外を読まないように制限
	uint32_t clusters = data->Superblock.clusters_per_card;
	if (clusters > maxclusters)
	{
		clusters = maxclusters;
	}
	for (uint32_t i = 1; i < clusters; i++)
	{
		char* buf = (char*)&data->Byte[clustersize * i];
		//PS2Dで始まったらPS2データ
		if (!strncmp((char*)((ICON_SYS*)buf)->PS2D, "PS2D", sizeof(((ICON_SYS*)buf)->PS2D)))
		{
			ICON_SYS* buf_icon_sys = (ICON_SYS*)buf;
			char strTitle[sizeof(buf_icon_sys->title_name_of_savegame)];
			StringCbPrintfA(strTitle, sizeof(buf_icon_sys->title_name_of_savegame), "%s", (buf_icon_sys->title_name_of_savegame));
			//文字コード変換
			CA2T tstrTitle(strTitle, 932);
			LVITEM lvi = { 0, };
			lvi.pszText = tstrTitle;
			lvi.mask = LVIF_TEXT;
			lvi.iItem = ListView_GetItemCount(hWnd);
			ListView_InsertItem(hWnd, (LPLVITEM)&lvi);
		}
		else if (buf[0] == 'S' && buf[1] == 'C')
		{
			//"SC"で始まったらPS1データ
			char strTitle[0x5f - 0x03];
			StringCchCopyA(strTitle, sizeof(strTitle), (char*)&buf[4]);
			//文字コード変換
			CA2T tstrTitle(strTitle, 932);

			LVITEM lvi = { 0, };
			lvi.pszText = tstrTitle;
			lvi.mask = LVIF_TEXT;
			lvi.iItem = ListView_GetItemCount(hWnd);
			ListView_InsertItem(hWnd, (LPLVITEM)&lvi);
		}
		else
		{
		}
	}

	ListView_SetColumnWidth(hWnd, 0, LVSCW_AUTOSIZE_USEHEADER);
	ListView_SetColumnWidth(hWnd, 1, LVSCW_AUTOSIZE_USEHEADER);
	return TRUE;
}

//カードから読んだ場合のデータリスト更新(for Development)
BOOL UpdateDataListfromCard(PS2MEMORYCARD* data)
{
	HWND hWnd = GetDlgItem(m_hWnd, IDC_LIST2);
	//リストクリア
	ListView_DeleteAllItems(hWnd);

	int fd;
	int r;
	fd = mcio_mcDopen(".");
	if (fd >= 0) {
		struct io_dirent dirent;
		_RPTN(_CRT_WARN, "---------- Filename ----------  |  Type  |  Size  | Last Modification (UTC)\n", NULL);
		do {
			r = mcio_mcDread(fd, &dirent);
			if ((r) && (strcmp(dirent.name, ".")) && (strcmp(dirent.name, ".."))) {
				int tabnum = (32 / 7) - (strlen(dirent.name) / 7);
				_RPTN(_CRT_WARN, "%s ", dirent.name);
				int i;
				for (i = 0; i < tabnum; i++)
					_RPTN(_CRT_WARN, "\t", NULL);
				if (!(dirent.stat.mode & sceMcFileAttrSubdir))
				{
					_RPTN(_CRT_WARN, "| <file> | ", NULL);
					char strTitle[256];
					StringCchCopyA(strTitle, sizeof(strTitle) / sizeof(strTitle[0]), dirent.name);
					//文字コード変換
					CA2T wstrTitle(strTitle, 932);
					LVITEM lvi = { 0, };
					lvi.pszText = wstrTitle;
					lvi.mask = LVIF_TEXT;
					lvi.iItem = ListView_GetItemCount(hWnd);
					ListView_InsertItem(hWnd, (LPLVITEM)&lvi);
				}
				else
				{
					_RPTN(_CRT_WARN, "| <dir>  | ", NULL);
					char strPath[256];
					StringCbPrintfA(strPath, sizeof(strPath) / sizeof(strPath[0]), dirent.name);
					//フォルダごとの処理
					int fd;
					fd = mcio_mcDopen(strPath);
					if (fd >= 0) {
						int r;
						struct io_dirent subdirent;
						//フォルダ内の各ファイルを探す
						do {
							r = mcio_mcDread(fd, &subdirent);
							if ((r) && (strcmp(subdirent.name, ".")) && (strcmp(subdirent.name, "..")))
							{
								//ファイルごとの処理
								char strPath2[520];
								StringCbPrintfA(strPath2, sizeof(strPath2) / sizeof(strPath2[0]), "%s/%s", strPath, subdirent.name);
								//ファイルを開く
								int fd;
								fd = mcio_mcOpen(strPath2, sceMcFileAttrReadable | sceMcFileAttrFile);
								if (fd >= 0) {
									char buf[sizeof(ICON_SYS)];
									mcio_mcRead(fd, &buf, sizeof(ICON_SYS));
									mcio_mcClose(fd);
									//PS2Dで始まったらPS2データ
									if (!strncmp((char*)((ICON_SYS*)buf)->PS2D, "PS2D", sizeof(((ICON_SYS*)buf)->PS2D)))
									{
										ICON_SYS* buf_icon_sys = (ICON_SYS*)buf;
										char strTitle[sizeof(buf_icon_sys->title_name_of_savegame)];
										StringCbPrintfA(strTitle, sizeof(buf_icon_sys->title_name_of_savegame), "%s", (buf_icon_sys->title_name_of_savegame));
										//文字コード変換
										CA2T tstrTitle(strTitle, 932);
										LVITEM lvi = { 0, };
										lvi.pszText = tstrTitle;
										lvi.mask = LVIF_TEXT;
										lvi.iItem = ListView_GetItemCount(hWnd);
										ListView_InsertItem(hWnd, (LPLVITEM)&lvi);
									}
									else if (buf[0] == 'S' && buf[1] == 'C')
									{
										//"SC"で始まったらPS1データ
										char strTitle[0x5f - 0x03];
										StringCchCopyA(strTitle, sizeof(strTitle), (char*)&buf[4]);
										//文字コード変換
										CA2T tstrTitle(strTitle, 932);

										LVITEM lvi = { 0, };
										lvi.pszText = tstrTitle;
										lvi.mask = LVIF_TEXT;
										lvi.iItem = ListView_GetItemCount(hWnd);
										ListView_InsertItem(hWnd, (LPLVITEM)&lvi);
									}
									else
									{
									}
								}
							}
						} while (r);
						mcio_mcDclose(fd);
					}
				}
				_RPTN(_CRT_WARN, "%-7d", dirent.stat.size);
				_RPTN(_CRT_WARN, "%02d/%02d/%04d-", dirent.stat.mtime.Month, dirent.stat.mtime.Day, dirent.stat.mtime.Year);
				_RPTN(_CRT_WARN, "%02d:%02d:%02d", dirent.stat.mtime.Hour, dirent.stat.mtime.Min, dirent.stat.mtime.Sec);
				_RPTN(_CRT_WARN, "\n", NULL);
			}
		} while (r);

		mcio_mcDclose(fd);
	}

	ListView_SetColumnWidth(hWnd, 0, LVSCW_AUTOSIZE_USEHEADER);
	ListView_SetColumnWidth(hWnd, 1, LVSCW_AUTOSIZE_USEHEADER);
	return TRUE;
}
