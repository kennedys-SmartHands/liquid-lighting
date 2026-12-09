plugins {
    id("com.android.application")
}

android {
    namespace = "com.liquidlighting.app"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.liquidlighting.app"
        minSdk = 26
        targetSdk = 35
        versionCode = 1
        versionName = "1.0"
    }
    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
}
// zero dependencies on purpose — plain WebView, fast first build
