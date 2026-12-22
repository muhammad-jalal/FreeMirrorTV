plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Static OpenSSL built by scripts/build-openssl-android.sh (preferred). If it is missing,
// fall back to Google's prefab OpenSSL package (shared libcrypto.so, needs the shared C++ STL).
val shippedAbis = listOf("arm64-v8a", "armeabi-v7a", "x86_64")
val staticOpenSsl = shippedAbis.all {
    file("src/main/cpp/third_party/openssl-android/$it/lib/libcrypto.a").exists()
}

android {
    namespace = "com.freemirror.tv"
    compileSdk = 35
    ndkVersion = "27.0.12077973"

    defaultConfig {
        applicationId = "com.freemirror.tv"
        minSdk = 24          // Android TV 7.0+
        targetSdk = 35
        versionCode = 1
        versionName = "1.0.0"

        ndk {
            // armeabi-v7a matters: many TV boxes run a 32-bit userland on 64-bit chips
            abiFilters += shippedAbis
        }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_STL=" + if (staticOpenSsl) "c++_static" else "c++_shared")
            }
        }
    }

    signingConfigs {
        // Optional: set these environment variables (e.g. as GitHub secrets) to sign with your own key.
        val ksFile = System.getenv("FM_KEYSTORE_FILE")
        if (ksFile != null && file(ksFile).exists()) {
            create("release") {
                storeFile = file(ksFile)
                storePassword = System.getenv("FM_KEYSTORE_PASSWORD")
                keyAlias = System.getenv("FM_KEY_ALIAS")
                keyPassword = System.getenv("FM_KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            // Optimized native code is essential for low latency: always ship release builds.
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
        }
        debug {
            externalNativeBuild { cmake { arguments += listOf("-DCMAKE_BUILD_TYPE=Release") } }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildFeatures {
        prefab = !staticOpenSsl
        buildConfig = true
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    packaging {
        jniLibs { useLegacyPackaging = false }
    }
}

dependencies {
    // OpenSSL is used for AirPlay pairing, FairPlay and stream decryption.
    if (!staticOpenSsl) {
        implementation("com.android.ndk.thirdparty:openssl:1.1.1q-beta-1")
    }
}
