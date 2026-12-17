import java.io.File
import java.security.MessageDigest
import org.gradle.api.GradleException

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

val robolectricApi36RuntimeArtifacts = configurations.create("robolectricApi36RuntimeArtifacts") {
    isCanBeConsumed = false
    isCanBeResolved = true
    isTransitive = false
}

val robolectricApi36RuntimeCoordinate =
    "org.robolectric:android-all-instrumented:16-robolectric-13921718-i7"
val robolectricApi36RuntimeJarName =
    "android-all-instrumented-16-robolectric-13921718-i7.jar"
val robolectricApi36RuntimeSha512 =
    "0576318b89abb0a1c9a760a61bb68ccd2d509b33164b8265d6b1fb587a4b7629e1e805b6c7f8fbefab94fc03c8db8100b1d4856a32728803c242d2677aa7ec76"
val robolectricApi36RuntimeDirectory = layout.buildDirectory.dir("generated/robolectric-runtime/api36")
val stagedRobolectricApi36RuntimeJar =
    robolectricApi36RuntimeDirectory.map { it.file(robolectricApi36RuntimeJarName) }

// Robolectric fetches Android SDK jars while tests run. Resolve the API 36 jar
// through Gradle, check Maven Central's published SHA-512, and supply that file
// from a local directory. The checksum is published at:
// https://repo1.maven.org/maven2/org/robolectric/android-all-instrumented/16-robolectric-13921718-i7/android-all-instrumented-16-robolectric-13921718-i7.jar.sha512
fun sha512Hex(file: File): String {
    val digest = MessageDigest.getInstance("SHA-512")
    file.inputStream().buffered().use { input ->
        val buffer = ByteArray(64 * 1024)
        while (true) {
            val count = input.read(buffer)
            if (count < 0) break
            digest.update(buffer, 0, count)
        }
    }
    return digest.digest().joinToString("") { byte -> "%02x".format(byte.toInt() and 0xff) }
}

/** Fails unless [file] exists and matches the pinned SHA-512. */
fun requireSha512(file: File, expected: String) {
    if (!file.isFile) {
        throw GradleException("Robolectric runtime artifact is missing: ${file.absolutePath}")
    }
    if (!expected.matches(Regex("[0-9a-f]{128}"))) {
        throw GradleException("Robolectric runtime SHA-512 must contain 128 lowercase hexadecimal characters")
    }
    val actual = sha512Hex(file)
    if (actual != expected) {
        throw GradleException("Robolectric runtime artifact SHA-512 mismatch: expected $expected, got $actual")
    }
}

val verifyRobolectricRuntimeChecksumGuard = tasks.register("verifyRobolectricRuntimeChecksumGuard") {
    doLast {
        // Use disposable bytes to exercise accepted, mismatched, and missing-file paths.
        val fixture = temporaryDir.resolve("checksum-fixture.jar")
        fixture.writeText("Robolectric runtime artifact verifier fixture\n", Charsets.UTF_8)
        val fixtureSha512 =
            "cba18b5e1f4757eab48c080b0c8c075c3220a173a0373b10b6cc3c2ae8b4e6131bf554066a812528dd83c3fe73dd1ea434b3cbec8f7f1fda3eb9259f3c8de760"
        requireSha512(fixture, fixtureSha512)

        val mismatchRejected = runCatching { requireSha512(fixture, "0".repeat(128)) }
            .exceptionOrNull() is GradleException
        if (!mismatchRejected) {
            throw GradleException("Robolectric runtime checksum guard accepted mismatched bytes")
        }

        val missing = temporaryDir.resolve("missing.jar")
        val missingRejected = runCatching { requireSha512(missing, fixtureSha512) }
            .exceptionOrNull() is GradleException
        if (!missingRejected) {
            throw GradleException("Robolectric runtime checksum guard accepted a missing artifact")
        }
    }
}

val stageRobolectricApi36Runtime = tasks.register("stageRobolectricApi36Runtime") {
    dependsOn(verifyRobolectricRuntimeChecksumGuard)
    inputs.files(robolectricApi36RuntimeArtifacts)
    inputs.property("expectedSha512", robolectricApi36RuntimeSha512)
    outputs.file(stagedRobolectricApi36RuntimeJar)
    outputs.upToDateWhen { false }
    doLast {
        val resolvedArtifact = robolectricApi36RuntimeArtifacts.singleFile
        if (resolvedArtifact.name != robolectricApi36RuntimeJarName) {
            throw GradleException(
                "Unexpected Robolectric runtime artifact: ${resolvedArtifact.name}; " +
                    "expected $robolectricApi36RuntimeJarName"
            )
        }
        requireSha512(resolvedArtifact, robolectricApi36RuntimeSha512)

        val stagedArtifact = stagedRobolectricApi36RuntimeJar.get().asFile
        stagedArtifact.parentFile.mkdirs()
        resolvedArtifact.copyTo(stagedArtifact, overwrite = true)
        requireSha512(stagedArtifact, robolectricApi36RuntimeSha512)
    }
}

tasks.withType<org.gradle.api.tasks.testing.Test>().configureEach {
    dependsOn(stageRobolectricApi36Runtime)
    systemProperty(
        "robolectric.dependency.dir",
        robolectricApi36RuntimeDirectory.get().asFile.absolutePath
    )
}

dependencies {
    // GameActivity inherits from AppCompatActivity; its AAR does not declare this dependency transitively.
    implementation("androidx.appcompat:appcompat:1.8.0")
    implementation("androidx.games:games-activity:4.4.2")
    implementation(project(":probe"))
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.mockito:mockito-core:5.24.0")
    testImplementation("org.robolectric:robolectric:4.16.1")
    add(robolectricApi36RuntimeArtifacts.name, robolectricApi36RuntimeCoordinate)
    testRuntimeOnly("org.apache.commons:commons-text:1.15.0") {
        isTransitive = false
    }
    androidTestImplementation("androidx.test:runner:1.6.2")
    androidTestImplementation("androidx.test:core:1.6.1")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
}
