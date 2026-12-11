plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// native/quest_app -> repo root. The models and version are the desktop app's own.
val repoRoot: File = rootDir.parentFile.parentFile
val appVersion = (findProperty("etvrVersion") as String?) ?: repoRoot.resolve("version.txt").readText().trim()
val modelAssets = layout.buildDirectory.dir("generated/etvrAssets")

val modelNames = listOf("NEXT_ETVR_121026.onnx")
// Sync, not Copy: a model that is no longer named must not stay in the APK.
val copyModels = tasks.register<Sync>("copyModels") {
    val models = repoRoot.resolve("eyetrackapp/assets/models")
    doFirst {
        modelNames.forEach { check(models.resolve(it).isFile) { "Missing model: ${models.resolve(it)}" } }
    }
    from(models) { include(modelNames) }
    into(modelAssets.map { it.dir("models") })
}

android {
    namespace = "org.eyetrackvr.quest"
    compileSdk = 34

    defaultConfig {
        applicationId = "org.eyetrackvr.quest"
        minSdk = 29
        targetSdk = 34
        versionCode = ((findProperty("etvrVersionCode") as String?) ?: "1").toInt()
        versionName = appVersion
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild {
            cmake {
                arguments += "-DANDROID_STL=c++_static"
                // A local EyeTrackVR-Calibration-Overlay checkout instead of the pinned release.
                ((findProperty("etvrOverlaySrc") as String?) ?: System.getenv("ETVR_OVERLAY_SRC"))?.let {
                    arguments += "-DETVR_OVERLAY_SRC=${File(it).absolutePath.replace('\\', '/')}"
                }
            }
        }
    }
    ndkVersion = "27.2.12479018"
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    buildFeatures { prefab = true }
    testOptions { unitTests.isReturnDefaultValues = true }
    buildTypes {
        release {
            isMinifyEnabled = false
            // Sideloaded: signed with this machine's debug key unless a release key is set up.
            signingConfig = signingConfigs.getByName("debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    sourceSets["main"].assets.srcDir(modelAssets)
    androidResources { noCompress += "onnx" }
    lint {
        abortOnError = false
        checkReleaseBuilds = false
    }
}

tasks.named("preBuild") { dependsOn(copyModels) }

dependencies {
    // Close to the desktop app's onnxruntime-directml, which runs these same models.
    implementation("com.microsoft.onnxruntime:onnxruntime-android:1.24.3")
    implementation("com.herohan:UVCAndroid:1.0.13")
    implementation("com.github.mik3y:usb-serial-for-android:3.9.0")
    // The calibration scene (src/main/cpp).
    implementation("org.khronos.openxr:openxr_loader_for_android:1.1.48")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")
}
