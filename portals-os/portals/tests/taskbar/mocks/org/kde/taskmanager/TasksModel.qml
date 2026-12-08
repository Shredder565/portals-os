// MOCK of TaskManager.TasksModel *type*: enum holder only (values as in
// plasma-workspace libtaskmanager/tasksmodel.h). The model instance the
// harness feeds to TaskBar is the Python MockTasksModel in render.py.
import QtQuick

QtObject {
    enum SortMode { SortDisabled, SortManual, SortAlpha, SortVirtualDesktop, SortActivity, SortLastActivated }
    enum GroupMode { GroupDisabled, GroupApplications }
}
