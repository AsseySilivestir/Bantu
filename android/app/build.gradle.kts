plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}
android {
    namespace = "org.bantu.splannes"
    compileSdk = 34
    defaultConfig {
        applicationId = "org.bantu.splannes"
        minSdk = 26
        targetSdk = 34
        versionCode = (System.getenv("APP_VERSION_CODE") ?: "1").toInt()
        versionName = System.getenv("APP_VERSION_NAME") ?: "1.0"
        ndk { abiFilters += listOf("arm64-v8a") }
    }
    // the engine is an executable: it must be extracted to nativeLibraryDir to be run
    packaging { jniLibs { useLegacyPackaging = true } }
    buildTypes {
        release { isMinifyEnabled = false }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}
