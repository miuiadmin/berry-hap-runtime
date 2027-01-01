import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.application")
    kotlin("android")
    kotlin("plugin.compose")
}

// Private Berry Android release key (backup: private repo miuiadmin/berry-android-signing).
val releaseKeystore: File? = run {
    val home = System.getProperty("user.home") ?: ""
    listOfNotNull(
        System.getenv("BERRY_KEYSTORE"),
        System.getenv("BERRY_KEYSTORE_PATH"),
        if (home.isNotBlank()) File(home, ".berry-keys/berry-android/berry-release.p12").absolutePath else null,
    ).map { File(it.replaceFirst(Regex("^~"), home)) }.firstOrNull { it.isFile }
}
val releaseStorePassword: String? = System.getenv("BERRY_KEYSTORE_PASSWORD")
    ?: releaseKeystore?.parentFile?.let { File(it, "password.txt") }?.takeIf { it.isFile }?.readText()?.trim()
val releaseKeyAlias: String = System.getenv("BERRY_KEY_ALIAS") ?: "berry-release"
val releaseKeyPassword: String? = System.getenv("BERRY_KEY_PASSWORD") ?: releaseStorePassword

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
        if (releaseKeystore != null && releaseStorePassword != null) {
            create("release") {
                storeFile = releaseKeystore
                storeType = "PKCS12"
                storePassword = releaseStorePassword
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPassword
                enableV1Signing = true
                enableV2Signing = true
            }
        }
    }

    buildTypes {
        getByName("debug") {
            signingConfigs.findByName("release")?.let { signingConfig = it }
        }
        getByName("release") {
            isMinifyEnabled = false
            signingConfigs.findByName("release")?.let { signingConfig = it }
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
