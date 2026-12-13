plugins {
    id("com.android.application")
}

android {
    ndkVersion = "28.2.13676358"

    namespace = "io.screenlatency.tool"
    compileSdk = 36
    testBuildType = "softwareSmoke"

    buildFeatures {
        prefab = true
        buildConfig = true
    }

    defaultConfig {
        applicationId = "io.screenlatency.tool"
        minSdk = 30
        targetSdk = 36
        versionCode = 1
        versionName = "0.1.0"
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"

        ndk {
            abiFilters += listOf("arm64-v8a", "x86_64")
        }

        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++17")
            }
        }
    }

    buildTypes {
        debug {
            buildConfigField("boolean", "SOFTWARE_SMOKE_ENABLED", "false")
        }
        create("softwareSmoke") {
            initWith(getByName("debug"))
            applicationIdSuffix = ".smoke"
            matchingFallbacks += listOf("debug")
            buildConfigField("boolean", "SOFTWARE_SMOKE_ENABLED", "true")
            externalNativeBuild {
                cmake {
                    arguments += "-DSCREEN_LATENCY_TEST_SMOKE=ON"
                }
            }
        }
        release {
            buildConfigField("boolean", "SOFTWARE_SMOKE_ENABLED", "false")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_21
        targetCompatibility = JavaVersion.VERSION_21
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
}

dependencies {
    // GameActivity inherits from AppCompatActivity; its AAR does not declare this dependency transitively.
    implementation("androidx.appcompat:appcompat:1.8.0")
    implementation("androidx.games:games-activity:4.4.2")
    implementation(project(":probe"))
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.mockito:mockito-core:5.24.0")
    testImplementation("org.robolectric:robolectric:4.16.1")
    androidTestImplementation("androidx.test:runner:1.6.2")
    androidTestImplementation("androidx.test:core:1.6.1")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
}
