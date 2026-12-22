// OpenWXSDR for Android (2.0.17-android). Same code base as Linux and
// Windows: the receiver is native/owxrx (libowxcore), the gateway is src/,
// the web UI is templates/ + static/. This project only adds the Android
// shell (USB permission, foreground service, WebView) and packages the rest.
pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}

dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
    }
}

rootProject.name = "OpenWXSDR"
include(":app")
