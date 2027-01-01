import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.application")
    kotlin("android")
    kotlin("plugin.compose")
}

android {
    namespace = "com.berry.hapruntime"
    compileSdk = 36

    defaultConfig {
        applicationId = "com.berry.hap.runtime"
        minSdk = 31 // Android 12+
        targetSdk = 36
        versionCode = 1
        versionName = "0.1.0-dev"

        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    signingConfigs {
        create("release") {
            // Unified Berry Android release key (same as berry-ipa-runtime / berryos-android; see docs/signing.md in berryos-android).
            storeFile = rootProject.file("keystore/berry-release.p12")
            storeType = "PKCS12"
            storePassword = System.getenv("BERRY_KEYSTORE_PASSWORD") ?: "berry-ipa-runtime"
            keyAlias = System.getenv("BERRY_KEY_ALIAS") ?: "berry-release"
            keyPassword = System.getenv("BERRY_KEY_PASSWORD") ?: "berry-ipa-runtime"
            enableV1Signing = true
            enableV2Signing = true
        }
    }

    buildTypes {
        getByName("debug") {
            signingConfig = signingConfigs.getByName("release")
        }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("release")
        }
    }

    buildFeatures {
        compose = true
        buildConfig = true
    }

    packaging {
        jniLibs {
            // 关键：将 libbhr_exec.so 释放到 nativeLibraryDir，满足 Android 10+ W^X execve 权限
            useLegacyPackaging = true
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_21
        targetCompatibility = JavaVersion.VERSION_21
    }

    kotlin {
        compilerOptions {
            jvmTarget.set(JvmTarget.JVM_21)
        }
    }
}

dependencies {
    implementation(project(":shared"))

    val composeBom = platform("androidx.compose:compose-bom:2025.05.00")
    implementation(composeBom)
    implementation("androidx.core:core-ktx:1.16.0")
    implementation("androidx.activity:activity-compose:1.10.1")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.foundation:foundation")

    testImplementation("junit:junit:4.13.2")
}
