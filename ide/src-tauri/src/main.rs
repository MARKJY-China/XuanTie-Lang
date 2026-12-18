// 玄铁铸造厂 —— Tauri 2 桌面壳入口
// v0.1 作用域:文件树 / Monaco+LSP / 一键运行 / 内嵌终端 / 铁铺 / 新建工程
// 空指针/禁用项见 ide/AGENTS.md 永久禁令:调试器 UI、插件系统、Git 界面(UI 设计器已解禁)
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod ailog;
mod docs;
mod docs_win;
mod fonts;
mod idewin;
mod fsops;
mod exec;
mod http;
mod ime;
mod lsp;
mod menubar;
mod preflight;
mod pty;
mod scaffold;
mod tiepmwin;
mod tools;

use std::collections::HashMap;
use std::sync::atomic::AtomicU32;
use std::sync::Mutex;

pub struct AppState {
    pub lsp: Mutex<HashMap<u32, lsp::LspSession>>,
    pub next_lsp_id: AtomicU32,
    pub pty: Mutex<HashMap<String, pty::PtySession>>,
    /// macOS 手动最大化:铺满可用工作区前保存的原窗口几何 (x, y, w, h)
    pub mac_prev_geom: Mutex<Option<(i32, i32, u32, u32)>>,
    /// 未保存文件数(前端 set_unsaved 同步;macOS 红点=隐藏时若 >0 留给 JS 询问)
    pub unsaved: AtomicU32,
}

// ---- 关机拦截:未保存文件数 >0 时阻止系统关机(WM_QUERYENDSESSION 返回 FALSE) ----
// 为什么在 Rust 做:系统关机是同步询问窗口过程的,JS 侧来不及应答;未保存数由前端在
// 每次内容变化/保存/开关文件时经 set_unsaved 同步过来,此处置于进程内原子量。
#[cfg(windows)]
mod shutdown_guard {
    use std::sync::atomic::{AtomicIsize, AtomicU32, Ordering};
    use std::sync::OnceLock;
    use tauri::{AppHandle, Emitter, Manager};
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        DefWindowProcW, SetWindowLongPtrW, GWLP_WNDPROC, WM_QUERYENDSESSION,
    };

    static UNSAVED: AtomicU32 = AtomicU32::new(0);
    static OLD_PROC: AtomicIsize = AtomicIsize::new(0);
    static APP: OnceLock<AppHandle> = OnceLock::new();

    pub fn set_unsaved(n: u32) {
        UNSAVED.store(n, Ordering::SeqCst);
    }

    unsafe extern "system" fn wnd_proc(
        hwnd: *mut core::ffi::c_void,
        msg: u32,
        wparam: usize,
        lparam: isize,
    ) -> isize {
        if msg == WM_QUERYENDSESSION {
            let n = UNSAVED.load(Ordering::SeqCst);
            if n > 0 {
                if let Some(app) = APP.get() {
                    if let Some(w) = app.get_webview_window("main") {
                        let _ = w.set_focus();
                    }
                    let _ = app.emit("shutdown-blocked", n);
                }
                return 0; // FALSE = 阻止本次关机(系统会给出"此应用阻止关机"的返回入口)
            }
            return 1; // TRUE = 允许关机
        }
        let old = OLD_PROC.load(Ordering::SeqCst);
        if old != 0 {
            let f: unsafe extern "system" fn(*mut core::ffi::c_void, u32, usize, isize) -> isize =
                core::mem::transmute(old);
            return f(hwnd, msg, wparam, lparam);
        }
        DefWindowProcW(hwnd, msg, wparam, lparam)
    }

    /// 窗口创建后挂接:替换窗口过程并链到原过程(只加一层关机询问,不改既有行为)
    pub fn install(app: AppHandle, window: &tauri::WebviewWindow) {
        let _ = APP.set(app);
        let Ok(hwnd) = window.hwnd() else { return };
        let hwnd = hwnd.0 as *mut core::ffi::c_void; // windows HWND 新类型 → windows-sys 裸指针
        unsafe {
            let old = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, wnd_proc as *const () as usize as isize);
            OLD_PROC.store(old, Ordering::SeqCst);
        }
    }
}

/// 前端同步未保存文件数(关窗/关机拦截共用;macOS 红点隐藏时判断是否留给 JS 询问)
#[tauri::command]
fn set_unsaved(app: tauri::AppHandle, n: u32) {
    use tauri::Manager;
    app.state::<AppState>()
        .unsaved
        .store(n, std::sync::atomic::Ordering::SeqCst);
    #[cfg(windows)]
    shutdown_guard::set_unsaved(n);
}

// ---- macOS 窗口最大化:单向铺满可用工作区(自动避开菜单栏与 Dock),带系统缩放动画 ----
// 为什么手写:macOS 上 toggleMaximize(系统 zoom)的目标不贴近整屏,与用户习惯不符;
// 故 macOS 上手动铺满 primary_monitor 的 work_area。单向语义:Mac 无 Windows 式
// 最大化,平铺即常态——双击总是铺满(窗口被移走后再次双击也会重新铺满),不还原。
// 动画:NSWindow setFrame:display:animate: 提供与系统一致的平铺动画。
// Windows/Linux 维持系统 toggleMaximize 语义(该 command 仅 macOS 生效)。
#[tauri::command]
fn mac_maximize(window: tauri::WebviewWindow, state: tauri::State<AppState>) -> Result<bool, String> {
    #[cfg(target_os = "macos")]
    {
        use objc2::rc::Id;
        use objc2_app_kit::NSWindow;
        use objc2_foundation::{NSPoint, NSRect, NSSize};
        let _ = state; // 单向铺满,不再记忆/还原原几何
        let monitor = window
            .primary_monitor()
            .map_err(|e| e.to_string())?
            .ok_or_else(|| "no primary monitor".to_string())?;
        let wa = monitor.work_area();
        let sf = window.scale_factor().map_err(|e| e.to_string())?;
        let msize = monitor.size();
        let x = wa.position.x as f64 / sf;
        let y_tl = wa.position.y as f64 / sf;
        let w = wa.size.width as f64 / sf;
        let h = wa.size.height as f64 / sf;
        // AppKit setFrame 用左下原点全局坐标:把 work_area(左上原点)翻转 Y
        let screen_h = msize.height as f64 / sf;
        let y_ns = screen_h - (y_tl + h);
        // tauri ns_window() 返回裸指针,retain 成 Id<NSWindow> 后调用带动画的 setFrame
        let ns_ptr = window.ns_window().map_err(|e| e.to_string())?;
        let ns: Id<NSWindow> = unsafe { Id::retain(ns_ptr.cast::<NSWindow>()) }
            .ok_or_else(|| "ns_window is null".to_string())?;
        ns.setFrame_display_animate(
            NSRect::new(NSPoint::new(x, y_ns), NSSize::new(w, h)),
            true,
            true,
        );
        Ok(true)
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = (window, state);
        Ok(false)
    }
}

/// 查询当前是否处于"铺满可用工作区"状态(供图标/尺寸记忆同步,不切换)
#[tauri::command]
fn mac_maximized(state: tauri::State<AppState>) -> Result<bool, String> {
    #[cfg(target_os = "macos")]
    {
        Ok(state.mac_prev_geom.lock().unwrap().is_some())
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = state;
        Ok(false)
    }
}

fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .plugin(tauri_plugin_opener::init())
        .plugin(tauri_plugin_updater::Builder::new().build())
        .plugin(tauri_plugin_clipboard_manager::init())
        .manage(AppState {
            lsp: Mutex::new(HashMap::new()),
            next_lsp_id: AtomicU32::new(1),
            pty: Mutex::new(HashMap::new()),
            mac_prev_geom: Mutex::new(None),
            unsaved: AtomicU32::new(0),
        })
        // 主窗口关闭拦截:Rust 同步 prevent(把"是否关闭"的决定权交给前端 handler),
        // 前端决定关闭时显式 destroy(脏文件询问/红点隐藏/放行);Destroyed 联动关闭控制台
        .on_window_event(|window, event| {
            if window.label() == "main" {
                if let tauri::WindowEvent::CloseRequested { api, .. } = event {
                    api.prevent_close();
                    // macOS:无未保存文件时红点=隐藏(Dock 常驻,保留状态),已隐藏(再次关闭/Dock 右键)=放行销毁;
                    // 有未保存文件则留给前端询问(不在此处理)
                    #[cfg(target_os = "macos")]
                    {
                        use tauri::Manager;
                        let n = window
                            .app_handle()
                            .state::<AppState>()
                            .unsaved
                            .load(std::sync::atomic::Ordering::SeqCst);
                        let dirty = n > 0;
                        eprintln!("[close-req] unsaved={n} dirty={dirty}");
                        if !dirty {
                            if window.is_visible().unwrap_or(true) {
                                let _ = window.hide();
                            } else {
                                let _ = window.destroy();
                            }
                        }
                    }
                }
                use tauri::Manager;
                if matches!(event, tauri::WindowEvent::Destroyed) {
                    eprintln!("[close-req] window DESTROYED");
                    // 窗口销毁:清掉残留 pty(重建窗口后 Rust 侧会话失效,前端会重建;不清理则报"会话已存在")
                    pty::kill_all(&window.app_handle().state::<AppState>());
                    if let Some(console) = window.app_handle().get_webview_window("ai-console") {
                        let _ = console.close();
                    }
                    if let Some(tw) = window.app_handle().get_webview_window("tiepm-window") {
                        let _ = tw.close();
                    }
                }
            }
        })
        .setup(|app| {
            // macOS:挂系统中文菜单栏(自绘菜单行在前端隐藏;点击经 menu-act 事件回前端)
            #[cfg(target_os = "macos")]
            {
                if let Ok(menu) = menubar::build_menu(app.handle()) {
                    let _ = app.set_menu(menu);
                }
            }
            // 关机拦截:窗口就绪后挂接 WM_QUERYENDSESSION 询问(仅 Windows;见 shutdown_guard)
            #[cfg(windows)]
            {
                use tauri::Manager;
                if let Some(w) = app.get_webview_window("main") {
                    // 无边框:配置里 decorations=true 是给 macOS 的 Overlay 标题栏用的,
                    // Windows 上会画出原生边框、和自绘标题栏叠成双层框 —— 只对 Windows 关掉。
                    let _ = w.set_decorations(false);
                    // 去掉原生边框后按最终窗口尺寸再居中一次,避免开局偏一角
                    let _ = w.center();
                    shutdown_guard::install(app.handle().clone(), &w);
                }
            }
            #[cfg(not(windows))]
            let _ = app;
            Ok(())
        })
        .on_menu_event(|app, event| {
            use tauri::Manager;
            // 菜单"退出"(⌘Q):直接销毁主窗口并退出(destroy 不走 closeRequested,不会被 JS 隐藏逻辑拦截)
            if event.id().as_ref() == "quit-app" {
                if let Some(w) = app.get_webview_window("main") {
                    let _ = w.destroy();
                }
                app.exit(0);
                return;
            }
            menubar::dispatch(app, event);
        })
        .invoke_handler(tauri::generate_handler![
            fsops::fs_read_file,
            fsops::fs_read_file_as,
            fsops::fs_write_file,
            fsops::fs_list_tree,
            fsops::fs_create_file,
            fsops::fs_create_dir,
            fsops::fs_rename,
            fsops::fs_delete,
            fsops::fs_exists,
            fsops::fs_list_dir,
            fsops::project_instructions,
            docs::docs_dir,
            docs::fetch_docs,
            docs::docs_index,
            docs::docs_search,
            docs::docs_examples,
            docs::primer_read,
            preflight::preflight_run,
            docs::primer_write,
            tools::attach_read,
            lsp::lsp_start,
            lsp::lsp_send,
            lsp::lsp_stop,
            pty::pty_start,
            pty::pty_write,
            pty::pty_resize,
            pty::pty_kill,
            tools::tool_locate,
            tools::tool_pao_support,
            tools::tool_version,
            tools::run_cache_dir,
            tools::is_elevated,
            tools::relaunch_as_admin,
            tools::tiepm_packages,
            tools::tiepm_remove,
            tools::tiepm_clean,
            tiepmwin::open_tiepm_window,
            docs_win::open_docs_window,
            idewin::open_ide_window,
            tiepmwin::tiepm_install_start,
            tiepmwin::tiepm_install_cancel,
            tiepmwin::tiepm_install_busy,
            tiepmwin::tiepm_install_current,
            http::http_json,
            http::http_stream,
            http::http_stream_abort,
            tools::settings_load,
            tools::settings_save,
            scaffold::scaffold_project,
            fonts::list_system_fonts,
            fonts::import_font,
            fonts::font_data_url,
            exec::exec_capture,
            exec::kill_all_exec,
            exec::spawn_external,
            ailog::ai_log_push,
            ailog::ai_log_fetch,
            ailog::ai_log_set_enabled,
            ailog::open_ai_console,
            http::web_fetch,
            http::web_render,
            http::web_search,
            mac_maximize,
            mac_maximized,
            menubar::menu_sync_recent,
            set_unsaved,
            ime::ime_set_mode,
        ])
        .build(tauri::generate_context!())
        .expect("玄铁铸造厂启动失败")
        .run(|app: &tauri::AppHandle<tauri::Wry>, event: tauri::RunEvent| {
            match event {
                // macOS 兜底:主窗口仍可见时拒绝退出(红点隐藏走 JS,正常退出先 destroy,到不了这里)
                tauri::RunEvent::ExitRequested { api, .. } => {
                    #[cfg(target_os = "macos")]
                    {
                        use tauri::Manager;
                        let vis = app
                            .get_webview_window("main")
                            .and_then(|w| w.is_visible().ok())
                            .unwrap_or(false);
                        eprintln!("[exit-req] main visible={vis}");
                        if vis {
                            api.prevent_exit();
                        }
                    }
                }
                // macOS:Dock 图标点击 → 窗口在则显示(隐藏保留状态),已销毁则重建
                // RunEvent::Reopen 只在 macOS 上存在;这个 arm 本身也要 cfg 掉,否则 Windows 编译 E0599
                #[cfg(target_os = "macos")]
                tauri::RunEvent::Reopen { .. } => {
                    use tauri::Manager;
                    if app.get_webview_window("main").is_none() {
                        let _ = rebuild_main_window(app);
                    } else if let Some(w) = app.get_webview_window("main") {
                        let _ = w.show();
                        let _ = w.set_focus();
                    }
                }
                _ => {}
            }
        });
}

/// macOS:Dock 点击时主窗口已销毁则按配置文件参数重建(尺寸/红绿灯样式与首启一致)
#[cfg(target_os = "macos")]
fn rebuild_main_window(app: &tauri::AppHandle<tauri::Wry>) -> tauri::Result<()> {
    use tauri::{WebviewUrl, WebviewWindowBuilder};
    let win = WebviewWindowBuilder::new(app, "main", WebviewUrl::App("index.html".into()))
        .title("玄铁铸造厂")
        .inner_size(1200.0, 780.0)
        .min_inner_size(960.0, 620.0)
        .center()
        .title_bar_style(tauri::TitleBarStyle::Overlay)
        .hidden_title(true)
        .build()?;
    win.set_focus()?;
    Ok(())
}
