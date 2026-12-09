plugins {
    id("com.android.application")
}

android {
    namespace = "com.liquidlighting.app"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.liquidlighting.app"
        minSdk = 26
        targetSdk = 34
        versionCode = 19
        versionName = "2.9"
    }
    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
}
// zero dependencies on purpose — plain WebView, fast first build
