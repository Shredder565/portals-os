// MOCK of org.kde.kscreenlocker Authenticator (PamAuthenticator, registered as an
// uncreatable type by kscreenlocker_greet). Only the enum is used from QML.
import QtQuick
QtObject {
    enum NoninteractiveAuthenticatorType {
        None = 0,
        Fingerprint = 1,
        Smartcard = 2
    }
}
