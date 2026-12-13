// Portals shell stand-in for PlasmaCore.Types (enum holder; values as in libplasma plasma.h)
import QtQuick

QtObject {
    enum Location { Floating, Desktop, FullScreen, TopEdge, BottomEdge, LeftEdge, RightEdge }
    enum FormFactor { Planar, MediaCenter, Horizontal, Vertical, Application }
    enum ItemStatus { UnknownStatus, PassiveStatus, ActiveStatus, NeedsAttentionStatus, RequiresAttentionStatus, AcceptingInputStatus, HiddenStatus }
    enum ImmutabilityType { Mutable = 1, UserImmutable = 2, SystemImmutable = 4 }
}
