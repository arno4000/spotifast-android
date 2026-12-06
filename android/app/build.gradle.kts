// Thin host for the Rust app (libspotifast.so, a winit NativeActivity) plus the Kotlin side
// of the Soloist runtime: AudioTrack sink, DNS resolver, foreground service.
//
// Native libraries are not built here; they are copied into src/main/jniLibs/arm64-v8a by
//   android/soloist/build.sh   (glibc runtime, shims; libglibc_*.so, libsol*.so)
//   cargo ndk ...              (libspotifast.so; see android/build.sh)
// The APK assembles fine without them, it just cannot run.
plugins {
    id("com.android.application") version "8.13.2"
    id("org.jetbrains.kotlin.android") version "2.2.21"
}

android {
    namespace = "rocks.spotifast.android"
    compileSdk = 36
    buildToolsVersion = "36.1.0" // the one the nix SDK ships

    defaultConfig {
        applicationId = "rocks.spotifast.android"
        minSdk = 31
        targetSdk = 36
        // CI sets these from the release tag (.github/workflows/android.yml).
        versionCode = System.getenv("SPOTIFAST_VERSION_CODE")?.toInt() ?: 1
        versionName = System.getenv("SPOTIFAST_VERSION_NAME") ?: "0.1"
        ndk { abiFilters += "arm64-v8a" }
    }

    // Release builds are signed with the key these variables point to (CI: repository
    // secrets); without them a release build comes out unsigned.
    val keystore = System.getenv("SPOTIFAST_KEYSTORE")
    if (keystore != null) {
        signingConfigs.create("release") {
            storeFile = file(keystore)
            storePassword = System.getenv("SPOTIFAST_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("SPOTIFAST_KEY_ALIAS")
            keyPassword = System.getenv("SPOTIFAST_KEY_PASSWORD")
        }
        buildTypes.getByName("release").signingConfig = signingConfigs.getByName("release")
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    packaging {
        jniLibs {
            // The Soloist binary and glibc are executed from the native library directory, so
            // they must be extracted to disk (the manifest sets extractNativeLibs to match)
            // and must not be stripped.
            useLegacyPackaging = true
            keepDebugSymbols += "**/*.so"
        }
    }
}

kotlin {
    compilerOptions { jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17) }
}
