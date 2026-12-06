/* Copyright 2024 the SumatraPDF project authors (see AUTHORS file).
   License: Simplified BSD (see COPYING.BSD) */

struct BrowserView;
struct BrowserViewCallback;
struct WebViewResourceResult;
struct BrowserWebviewWnd;

// Which embedded browser hosts the document. Auto = WebView2 when installed.
enum class HtmlBackend {
    Auto,
    IE,
    WebView2,
};

void SetHtmlBackend(HtmlBackend);

enum class BrowserFirstPaint {
    Unavailable,
    Pending,
    Ready
};
BrowserFirstPaint BrowserViewPrepareFirstPaint(BrowserView*);

constexpr UINT kWmBrowserScrollChanged = WM_APP + 0x422;
bool BrowserViewGetVerticalScroll(BrowserView*, SCROLLINFO&);
void BrowserViewScrollToY(BrowserView*, int y);

// Hosts a document's HTML content (CHM, markdown) in an embedded browser:
// WebView2 when available, otherwise IE.
class BrowserDocView {
    friend struct BrowserWebviewWnd;

  public:
    bool canGoBack = false;
    bool canGoForward = false;

    // The caller keeps cb alive until the view is destroyed.
    static BrowserDocView* Create(HWND hwndParent, BrowserViewCallback* cb, Str virtualHostPrefix = {});
    ~BrowserDocView();

    // show/hide without destroying the browser (tab switch). Creating a WebView2
    // is expensive, so markdown/CHM keep the view and only hide it when leaving
    // the tab; SetVisible(true) reattaches the canvas subclass and shows it.
    void SetVisible(bool show);
    bool IsVisible() const;
    void RefreshControllerSurface();
    BrowserFirstPaint PrepareFirstPaint();

    void NavigateToDataUrl(Str url);
    void GoBack();
    void GoForward();
    bool CanGoBack() const;
    bool CanGoForward() const;
    void SetZoomPercent(int zoom);
    int GetZoomPercent() const;
    // Scroll position is in CSS pixels of the hosted document.
    // Returns (-1, -1) if it isn't known (e.g. nothing scrolled yet).
    Point GetScrollPos() const;
    bool GetVerticalScroll(SCROLLINFO&) const;
    void ScrollToY(int y);
    void SetScrollPos(Point pos);
    void PrintCurrentPage(bool showUI);
    void FindInCurrentPage();
    // in-page find with our own UI (WebView2 backend only)
    bool CanFindInPage() const;
    void FindStart(Str term, bool matchCase, bool wholeWord, int gen, int gotoIdx);
    void FindAllPages(const StrVec& pageUrls, Str term, bool matchCase, bool wholeWord, int gen);
    void FindGoto(int idx);
    void FindClear();
    void Eval(Str js);
    void SelectAll();
    void CopySelection();
    bool CapturePng(const Func1<Str>& done);
    LRESULT SendMsg(UINT msg, WPARAM wp, LPARAM lp);

  private:
    enum class Backend {
        None,
        IE,
        WebView2,
    };

    Backend backend = Backend::None;
    HWND hwndParent = nullptr;
    BrowserViewCallback* cb = nullptr;
    class HtmlWindow* ie = nullptr;
    struct WebviewWnd* wv = nullptr;
    UINT_PTR subclassId = 0;
    int zoomPercent = 100;
    // last scroll position reported by the WebView2 content (in CSS pixels);
    // (-1, -1) means "not known yet". The IE backend reads scroll state
    // synchronously instead and doesn't use this.
    Point webviewScrollPos = Point(-1, -1);
    int contentHeight = 0;
    int viewportHeight = 0;
    Str virtualHost;
    WStr virtualHostW;

    bool CreateWebView2();
    TempStr ScrollReportScript() const;
    void EvalScroll(Str js);
    void RequestFirstPaint();
    void SubclassParent();
    void UnsubclassParent();
    bool visible = false;
    bool forwardingWheel = false;
    bool docLoaded = false;
    enum class PaintState {
        Loading,
        Loaded,
        Requested,
        Ready
    };
    PaintState firstPaint = PaintState::Loading;
    int navigationGeneration = 0;
    bool printPending = false;
    static LRESULT CALLBACK ParentWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR subclassId,
                                          DWORD_PTR data);
    static bool ResourceGet(void* ctx, Str path, WebViewResourceResult* res);
    static bool NavigationStarting(void* ctx, Str url, bool newWindow);
    static void NavigationCompleted(void* ctx, Str url, bool success);
    static void HistoryChanged(void* ctx, bool canGoBack, bool canGoForward);
};
