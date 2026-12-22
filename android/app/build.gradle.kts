// OpenWXSDR Android app: the shared gateway (src/, templates/, static/) on
// embedded Python (Chaquopy), the shared receiver (native/owxrx) as
// libowxcore, and a small Kotlin shell.
plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.android)
    alias(libs.plugins.chaquopy)
}

// The repository root (OpenWXSDR2), one level above android/.
val owxRoot: File = rootProject.projectDir.parentFile

android {
    namespace = "de.openwx.sdr"
    compileSdk = 35

    defaultConfig {
        applicationId = "de.openwx.sdr"
        minSdk = 28            // Android 9 (Nexus 7)
        targetSdk = 35
        versionCode = 11
        versionName = "2.0.18.009"
        ndk {
            // 64-bit only: arm64 phones/tablets, x86_64 for the emulator
            // (Chaquopy has no Python 3.12 for 32-bit ARM).
            abiFilters += listOf("arm64-v8a", "x86_64")
        }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_STL=c++_static", "-DOWX_ROOT_DIR=${owxRoot.absolutePath.replace('\\', '/')}")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    packaging {
        // libowxcore.so as a real file in nativeLibraryDir: Python's ctypes
        // loads it by path.
        jniLibs { useLegacyPackaging = true }
    }

    sourceSets["main"].assets.srcDir(layout.buildDirectory.dir("generated/owx-assets"))
}

kotlin {
    compilerOptions {
        jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
    }
}

chaquopy {
    defaultConfig {
        version = "3.12"
        pip {
            // Pure-Python gateway dependencies (requirements.txt without the
            // Linux-only and optional native ones: numpy/scipy/Pillow/psutil
            // follow when a feature needs them on Android).
            install("Flask")
            install("Flask-Cors")
            install("PyYAML")
            install("requests")
            install("paho-mqtt")
            install("python-dateutil")
            install("pytz")
        }
        pyc {
            src = false
        }
    }
}

// The shared OpenWXSDR files go into the APK as assets (owx/...); the app
// unpacks them on the first start of each version (AssetInstaller), so
// Flask finds templates/ and static/ as real files.
val copyOpenWXSDR = tasks.register<Sync>("copyOpenWXSDR") {
    from(owxRoot) {
        include("openwxsdr.py", "config.yaml.example", "CHANGELOG.md", "LICENSE")
        include("src/**", "templates/**", "static/**", "assets/**")
        exclude("**/__pycache__/**", "**/*.pyc")
    }
    into(layout.buildDirectory.dir("generated/owx-assets/owx"))
}
tasks.named("preBuild") { dependsOn(copyOpenWXSDR) }

dependencies {
    implementation(libs.androidx.core.ktx)
}
