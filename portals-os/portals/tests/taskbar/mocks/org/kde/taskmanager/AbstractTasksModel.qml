// MOCK of TaskManager.AbstractTasksModel role enum (Qt::UserRole + 1 ...),
// order as in libtaskmanager/abstracttasksmodel.h (Plasma 6.3).
import QtQuick

QtObject {
    enum AdditionalRoles {
        AppId = 257, AppName, GenericName, LauncherUrl, LauncherUrlWithoutIcon, WinIdList,
        MimeType, MimeData, IsWindow, IsStartup, IsLauncher, HasLauncher, IsGroupParent,
        ChildCount, IsGroupable, IsActive, IsClosable, IsMovable, IsResizable, IsMaximizable,
        IsMaximized, IsMinimizable, IsMinimized, IsKeepAbove, IsKeepBelow, IsFullScreenable,
        IsFullScreen, IsShadeable, IsShaded, IsVirtualDesktopsChangeable, VirtualDesktops,
        IsOnAllVirtualDesktops, Geometry, ScreenGeometry, Activities, IsDemandingAttention,
        SkipTaskbar, SkipPager, AppPid, StackingOrder, LastActivated, ApplicationMenuServiceName,
        ApplicationMenuObjectPath, IsHidden, CanLaunchNewInstance
    }
}
