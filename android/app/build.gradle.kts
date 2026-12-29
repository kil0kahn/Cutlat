plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.cutlat.sender"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.cutlat.sender"
        minSdk = 29
        targetSdk = 33
        versionCode = 3
        versionName = "1.2"
    }

    signingConfigs {
        create("release") {
            val ksPath = System.getenv("CUTLAT_KEYSTORE_PATH")
            if (!ksPath.isNullOrBlank()) {
                storeFile = file(ksPath)
                storePassword = System.getenv("CUTLAT_KEYSTORE_PASSWORD") ?: "cutlatrelease"
                keyAlias = System.getenv("CUTLAT_KEY_ALIAS") ?: "cutlat"
                keyPassword = System.getenv("CUTLAT_KEY_PASSWORD") ?: "cutlatrelease"
            }
            enableV1Signing = true
            enableV2Signing = true
            enableV3Signing = true
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isDebuggable = false
            isMinifyEnabled = false
            val ksPath = System.getenv("CUTLAT_KEYSTORE_PATH")
            if (!ksPath.isNullOrBlank()) {
                signingConfig = signingConfigs.getByName("release")
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    // Pure Android SDK + Kotlin stdlib (no AppCompat/Material bloat)
}
