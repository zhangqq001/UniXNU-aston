$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Repo = Split-Path -Parent $Root
$Toolchain = 'D:\antigravity\.toolchain'
$JavaHome = Join-Path $Toolchain 'jdk17\jdk-17.0.21.1+2'
$JdkBin = Join-Path $JavaHome 'bin'
$env:JAVA_HOME = $JavaHome
$env:Path = "$JdkBin;$($env:Path)"
$BuildTools = Join-Path $Toolchain 'android-sdk\build-tools\34.0.0'
$AndroidJar = Join-Path $Toolchain 'android-sdk\platforms\android-34\android.jar'

$Javac = Join-Path $JdkBin 'javac.exe'
$Java = Join-Path $JdkBin 'java.exe'
$Keytool = Join-Path $JdkBin 'keytool.exe'
$Aapt2 = Join-Path $BuildTools 'aapt2.exe'
$D8 = Join-Path $BuildTools 'd8.bat'
$Zipalign = Join-Path $BuildTools 'zipalign.exe'
$Apksigner = Join-Path $BuildTools 'apksigner.bat'

$BuildDir = Join-Path $Root 'build'
if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir }
$TestOut = Join-Path $BuildDir 'test-classes'
$ResFlat = Join-Path $BuildDir 'res-flat'
$GenSrc = Join-Path $BuildDir 'gen'
$Classes = Join-Path $BuildDir 'classes'
$DexOut = Join-Path $BuildDir 'dex'
New-Item -ItemType Directory -Force -Path $TestOut, $ResFlat, $GenSrc, $Classes, $DexOut | Out-Null

# 1. Host unit test against real 0cc9d55 shngroot-preflash.bin
$Preflash = Join-Path (Split-Path -Parent $Repo) 'backup\gpt-final-0cc9d55\artifacts\shngroot-preflash.bin'
if (-not (Test-Path $Preflash)) {
    throw "Missing preflash fixture: $Preflash"
}
& $Javac -encoding UTF-8 -d $TestOut `
    (Join-Path $Root 'src\org\unixnu\aston\manager\PartitionCodec.java') `
    (Join-Path $Root 'test\PartitionCodecTest.java')
if ($LASTEXITCODE -ne 0) { throw "Host test compile failed" }
& $Java -cp $TestOut PartitionCodecTest $Preflash
if ($LASTEXITCODE -ne 0) { throw "PartitionCodecTest failed" }

# 2. Compile resources & link base APK
$ResFiles = Get-ChildItem (Join-Path $Root 'res') -Recurse -File | ForEach-Object { $_.FullName }
& $Aapt2 compile --dir (Join-Path $Root 'res') -o (Join-Path $BuildDir 'res.zip')
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed" }

$Unaligned = Join-Path $BuildDir 'app-unaligned.apk'
& $Aapt2 link `
    -o $Unaligned `
    -I $AndroidJar `
    --manifest (Join-Path $Root 'AndroidManifest.xml') `
    --java $GenSrc `
    (Join-Path $BuildDir 'res.zip')
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed" }

# 3. Compile Java sources
$JavaSources = Get-ChildItem (Join-Path $Root 'src'), $GenSrc -Recurse -Filter '*.java' | ForEach-Object { $_.FullName }
& $Javac -encoding UTF-8 --release 11 -classpath $AndroidJar -d $Classes $JavaSources
if ($LASTEXITCODE -ne 0) { throw "javac failed" }

# 4. Dex
$ClassFiles = Get-ChildItem $Classes -Recurse -Filter '*.class' | ForEach-Object { $_.FullName }
& $D8 --lib $AndroidJar --min-api 29 --output $DexOut $ClassFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed" }

# 5. Add classes.dex into APK, zipalign, sign
Copy-Item (Join-Path $DexOut 'classes.dex') (Join-Path $BuildDir 'classes.dex')
Push-Location $BuildDir
try {
    $Jar = Join-Path $JdkBin 'jar.exe'
    & $Jar -uf $Unaligned 'classes.dex'
    if ($LASTEXITCODE -ne 0) { throw "jar add classes.dex failed" }
} finally {
    Pop-Location
}

$Aligned = Join-Path $BuildDir 'app-aligned.apk'
& $Zipalign -f -p 4 $Unaligned $Aligned
if ($LASTEXITCODE -ne 0) { throw "zipalign failed" }

$Keystore = Join-Path $Root 'debug.keystore'
if (-not (Test-Path $Keystore)) {
    & $Keytool -genkeypair -v -keystore $Keystore -storepass android -alias androiddebugkey -keypass android `
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=UniXNU Aston,O=UniXNU,C=CN" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "keytool failed" }
}

$FinalApk = Join-Path $BuildDir 'AstonUniXNUManager.apk'
& $Apksigner sign --ks $Keystore --ks-pass pass:android --key-pass pass:android --out $FinalApk $Aligned
if ($LASTEXITCODE -ne 0) { throw "apksigner sign failed" }

& $Apksigner verify --verbose $FinalApk
if ($LASTEXITCODE -ne 0) { throw "apksigner verify failed" }

Write-Output "BUILT_APK=$FinalApk"
Get-FileHash $FinalApk -Algorithm SHA256 | Format-List
