#requires -Version 7.2
# Run pwsh -File build.ps1 first, then pwsh -File tools/build_installer.ps1.
# All inputs are local. Never package a directory recursively.
[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$source = Join-Path $PSScriptRoot 'setup'
$bin = Join-Path $root 'bin'
$build = Join-Path $root 'build'
$release = Join-Path $build 'Release'
$output = Join-Path $build 'installers/client'
$stage = Join-Path $build ('setup-' + [guid]::NewGuid().ToString('N'))
$framework = Join-Path $env:SystemRoot 'Microsoft.NET/Framework64/v4.0.30319'
$compiler = Join-Path $framework 'csc.exe'
$filename = 'Relay-Client-Setup-win-x64.exe'
$program = 'FileStationDesktop.exe'

function Assert-SetupPath([string]$Path, [bool]$Directory) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -ne $Directory -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "安装器构建只接受普通文件和目录 $Path"
    }
    if (!$Directory -and !$item.Length) { throw "文件为空 $Path" }
}

function Get-SetupDigest([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToUpperInvariant()
}

function Get-BuildValue([string]$Pattern) {
    $cache = Join-Path $build 'CMakeCache.txt'
    $entry = @(Select-String -LiteralPath $cache -CaseSensitive -Pattern $Pattern)
    if ($entry.Count -ne 1) { throw '无法确认构建配置，请先运行 build.ps1' }
    return $entry[0].Matches[0].Groups[1].Value
}

function Assert-ClientProgram([string]$Path, [hashtable]$Package) {
    $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($Path)
    $file = ($info.FileMajorPart, $info.FileMinorPart, $info.FileBuildPart, $info.FilePrivatePart) -join '.'
    $product = ($info.ProductMajorPart, $info.ProductMinorPart, $info.ProductBuildPart, $info.ProductPrivatePart) -join '.'
    if ($info.OriginalFilename -cne $program -or $info.ProductName -cne $Package.Name -or
        $info.ProductVersion -cne $Package.Version -or $info.FileVersion -cne $Package.Version -or
        $file -cne "$($Package.Version).0" -or $product -cne $file) {
        throw '主程序与本项目的产品名或版本不符，请重新运行 build.ps1'
    }
    $image = [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($Path))
    foreach ($marker in '服务器设置', 'server.json') {
        $utf8 = [Text.Encoding]::Latin1.GetString([Text.Encoding]::UTF8.GetBytes($marker))
        $wide = [Text.Encoding]::Latin1.GetString([Text.Encoding]::Unicode.GetBytes($marker))
        if (!$image.Contains($utf8) -and !$image.Contains($wide)) {
            throw '主程序不支持独立配置服务器，请重新运行 build.ps1'
        }
    }
}

function Get-ClientManifest([hashtable]$Package) {
    # Names mirror publish_relay.cmake. Only numeric FFmpeg ABI suffixes vary.
    $runtime = @('msvcp140.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')
    $names = @($program, 'vulkan-1.dll', 'pdfium.dll', 'dusk-poster.png', 'SVG-NOTICES.txt') + $runtime
    $licenses = @(
        'LICENSE', 'abseil.txt', 'agg23.txt', 'dragonbox-Apache2-LLVM.txt', 'dragonbox-Boost.txt'
        'fast_float.txt', 'freetype.txt', 'harfbuzz.txt', 'highway.txt', 'icu.txt', 'lcms.txt'
        'libjpeg_turbo.ijg', 'libjpeg_turbo.md', 'libopenjpeg.txt', 'libpng.txt', 'llvm-libc.txt'
        'pdfium.txt', 'simdutf.txt', 'zlib.txt'
    )
    foreach ($license in $licenses) { $names += "licenses/pdfium/$license" }
    $folders = @('', 'licenses', 'licenses/pdfium')
    if ((Get-BuildValue '^RELAY_ENABLE_FFMPEG:BOOL=(ON|OFF)$') -ceq 'ON') {
        $files = Get-ChildItem -LiteralPath $bin -File -Force
        foreach ($part in 'avformat', 'avcodec', 'avutil', 'swscale', 'swresample') {
            $found = @($files | Where-Object { $_.Name -cmatch "^$part-[0-9]+\.dll$" })
            if ($found.Count -ne 1) { throw "需要唯一的 $part 动态库，请清理 bin 并重新构建" }
            $names += $found[0].Name
        }
        $folders += 'licenses/ffmpeg'
        $names += 'licenses/ffmpeg/LICENSE.txt'
    }
    foreach ($folder in $folders) {
        $dir = Join-Path $bin $folder
        Assert-SetupPath $dir $true
        foreach ($item in Get-ChildItem -LiteralPath $dir -Force) {
            $name = [IO.Path]::GetRelativePath($bin, $item.FullName).Replace('\','/')
            if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                ($item.PSIsContainer -and $folders -cnotcontains $name) -or
                (!$item.PSIsContainer -and $names -cnotcontains $name)) {
                throw "bin 中存在清单外文件或链接，请先移出 $name"
            }
        }
    }
    $manifest = [ordered]@{}
    foreach ($name in $names) {
        $path = Join-Path $bin $name
        Assert-SetupPath $path $false
        if ($name -match '\.(exe|dll)$') {
            $pe = [Reflection.PortableExecutable.PEReader]::new([IO.File]::OpenRead($path))
            try {
                $headers = $pe.PEHeaders
                if ($headers.CoffHeader.Machine -ne [Reflection.PortableExecutable.Machine]::Amd64 -or
                    $headers.PEHeader.Magic -ne [Reflection.PortableExecutable.PEMagic]::PE32Plus -or
                    $headers.IsDll -ne $name.EndsWith('.dll')) {
                    throw "需要正确的 Windows x64 程序或动态库 $name"
                }
            } finally { $pe.Dispose() }
        }
        if ($name -ceq $program) { Assert-ClientProgram $path $Package }
        $hash = Get-SetupDigest $path
        if ($runtime -cnotcontains $name) {
            $original = if ($name -ceq 'vulkan-1.dll') { Join-Path $root 'dist/Relay/vulkan-1.dll' }
                        else { Join-Path $release $name }
            if ($hash -cne (Get-SetupDigest $original)) { throw "bin 文件与构建产物不同 $name" }
        }
        $manifest[$name] = @{ Path=$path; Size=(Get-Item -LiteralPath $path).Length; Hash=$hash }
    }
    return $manifest
}

function Write-ClientZip([string]$Path, $Manifest) {
    $archive = [IO.Compression.ZipFile]::Open($Path, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($name in $Manifest.Keys) {
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $archive, $Manifest[$name].Path, $name, [IO.Compression.CompressionLevel]::Optimal)
        }
    } finally { $archive.Dispose() }
    $archive = [IO.Compression.ZipFile]::OpenRead($Path)
    try {
        $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
        if ($archive.Entries.Count -ne $Manifest.Count) { throw '压缩包文件数量不符' }
        foreach ($entry in $archive.Entries) {
            $name = $entry.FullName
            if ($Manifest.Keys -cnotcontains $name -or !$seen.Add($name) -or $entry.Length -ne $Manifest[$name].Size) {
                throw "压缩包条目不符 $name"
            }
            $stream = $entry.Open()
            try { $hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)) }
            finally { $stream.Dispose() }
            if ($hash -cne $Manifest[$name].Hash) { throw "压缩包内容校验失败 $name" }
        }
    } finally { $archive.Dispose() }
}

function Write-ProductSource([hashtable]$Package, $Manifest) {
    [long]$size = 0
    $files = foreach ($name in $Manifest.Keys) {
        $size += $Manifest[$name].Size
        '            "' + $name + '",'
    }
    $version = $Package.Version
    $cs = @"
using System.Reflection;
[assembly: AssemblyVersion("$version.0")]
[assembly: AssemblyFileVersion("$version")]
[assembly: AssemblyInformationalVersion("$version")]
[assembly: AssemblyProduct("$($Package.Name)")]
#if UNINSTALLER
[assembly: AssemblyTitle("$($Package.Name) 卸载程序")]
#else
[assembly: AssemblyTitle("$($Package.Name) 安装程序")]
#endif
namespace ShipSetup {
    internal static class Product {
        public const string Id = "FileStationDesktop";
        public const string Name = "$($Package.Name)";
        public const string Exe = "$program";
        public const string Version = "$version";
        public const string Uninstaller = "Uninstall.exe";
        public const string ZipHash = "$($Package.ZipHash)";
        public const long Size = $(($size).ToString([Globalization.CultureInfo]::InvariantCulture))L;
        public static readonly string[] Files = new string[] {
$($files -join [Environment]::NewLine)
        };
    }
}
"@
    [IO.File]::WriteAllText($Package.Product, $cs, [Text.UTF8Encoding]::new($true))
}

function Invoke-SetupCompiler([hashtable]$Package, [switch]$Uninstall) {
    $options = @(
        '/noconfig', '/nologo', '/langversion:5', '/codepage:65001',
        '/target:winexe', '/platform:x64', '/optimize+', '/debug-',
        "/win32manifest:$source\app.manifest", "/win32icon:$source\parcel.ico"
    )
    foreach ($assembly in 'System', 'System.Core', 'System.IO.Compression', 'System.Windows.Forms',
             'Microsoft.CSharp', 'System.Xaml', 'System.Xml', 'System.Drawing',
             'WPF\WindowsBase', 'WPF\PresentationCore', 'WPF\PresentationFramework') {
        $options += "/reference:$framework\$assembly.dll"
    }
    if ($Uninstall) {
        $options += '/define:UNINSTALLER', '/main:ShipSetup.Uninstaller', "/out:$($Package.Remove)"
        $sources = @("$source\Uninstall.cs")
    } else {
        $options += '/main:ShipSetup.Wizard', "/out:$($Package.Setup)",
            "/resource:$($Package.Zip),payload.zip", "/resource:$($Package.Remove),uninstall.exe",
            "/resource:$source\Wizard.xaml,Wizard.xaml", "/resource:$source\parcel.ico,parcel.ico"
        $sources = @("$source\Install.cs", "$source\Wizard.cs")
    }
    $sources += $Package.Product, "$source\Common.cs", "$source\Shell.cs"
    & $compiler @options @sources
    if ($LASTEXITCODE -ne 0) { throw "$($Package.Name) 安装组件编译失败，退出码 $LASTEXITCODE" }
}

function Assert-SetupImage([string]$Path, [hashtable]$Package, [hashtable]$Resources) {
    # PEReader reads metadata and resource bytes only. Neither EXE is loaded
    # into the process or executed during packaging.
    $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($Path)
    if ($info.ProductName -cne $Package.Name -or $info.ProductVersion -cne $Package.Version -or
        $info.OriginalFilename -cne [IO.Path]::GetFileName($Path)) {
        throw "安装组件产品信息不匹配 $Path"
    }
    $pe = [Reflection.PortableExecutable.PEReader]::new([IO.File]::OpenRead($Path))
    try {
        $headers = $pe.PEHeaders
        $metadata = [Reflection.Metadata.PEReaderExtensions]::GetMetadataReader($pe)
        if ($headers.CoffHeader.Machine -ne [Reflection.PortableExecutable.Machine]::Amd64 -or
            $headers.PEHeader.Subsystem -ne [Reflection.PortableExecutable.Subsystem]::WindowsGui -or
            $metadata.GetAssemblyDefinition().Version.ToString() -cne "$($Package.Version).0" -or
            $metadata.ManifestResources.Count -ne $Resources.Count) {
            throw "安装组件架构、版本或资源数不匹配 $Path"
        }
        $directory = $headers.CorHeader.ResourcesDirectory
        $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
        foreach ($handle in $metadata.ManifestResources) {
            $entry = $metadata.GetManifestResource($handle)
            $name = $metadata.GetString($entry.Name)
            if (!$entry.Implementation.IsNil -or $Resources.Keys -cnotcontains $name -or !$seen.Add($name)) {
                throw "安装器含意外资源 $name"
            }
            $section = $pe.GetSectionData($directory.RelativeVirtualAddress)
            $length = $section.GetReader([int]$entry.Offset, 4).ReadInt32()
            $start = [int]$entry.Offset + 4
            if ($length -le 0 -or $start + $length -gt $directory.Size) { throw "安装器资源长度无效 $name" }
            $bytes = $section.GetReader($start, $length).ReadBytes($length)
            $hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
            if ($hash -cne $Resources[$name]) { throw "安装器嵌入资源 SHA256 不符 $name" }
        }
    } finally { $pe.Dispose() }
}

Assert-SetupPath $compiler $false
foreach ($folder in $source, $build, $release, $bin) { Assert-SetupPath $folder $true }
foreach ($file in 'app.manifest','parcel.ico','Wizard.xaml','Common.cs','Shell.cs','Uninstall.cs','Install.cs','Wizard.cs') {
    Assert-SetupPath (Join-Path $source $file) $false
}
foreach ($folder in (Join-Path $build 'installers'), $output) {
    if (Test-Path -LiteralPath $folder) { Assert-SetupPath $folder $true }
}
if (Test-Path -LiteralPath $output) {
    foreach ($item in Get-ChildItem -LiteralPath $output -Force) {
        Assert-SetupPath $item.FullName $false
        if ($item.Name -cnotin ($filename, 'SHA256SUMS.txt')) {
            throw "请先移走安装器目录中的其他文件 $($item.Name)"
        }
    }
}

$version = Get-BuildValue '^CMAKE_PROJECT_VERSION:STATIC=([0-9]+\.[0-9]+\.[0-9]+)$'
$rc = [IO.File]::ReadAllText((Join-Path $root 'src/relay_version.rc.in'))
$product = [regex]::Match($rc, 'VALUE\s+"ProductName",\s*"([\p{L}\p{N} ._-]+)\\0"')
if (!$product.Success) { throw '无法确认产品名称' }
$package = @{
    Name = $product.Groups[1].Value
    Version = $version
    Zip = Join-Path $stage 'payload.zip'
    Product = Join-Path $stage 'Product.cs'
    Remove = Join-Path $stage 'Uninstall.exe'
    Setup = Join-Path $stage $filename
    Sums = Join-Path $stage 'SHA256SUMS.txt'
}
$manifest = Get-ClientManifest $package
[void][IO.Directory]::CreateDirectory($stage)
$lock = $null
try {
    Write-ClientZip $package.Zip $manifest
    $lock = [IO.File]::OpenRead($package.Zip)
    $package.ZipHash = Get-SetupDigest $package.Zip
    Write-Host "已核验普通版 $version，共 $($manifest.Count) 个文件。"
    Write-ProductSource $package $manifest
    Invoke-SetupCompiler $package -Uninstall
    Assert-SetupImage $package.Remove $package @{}
    $resources = @{
        'payload.zip' = $package.ZipHash
        'uninstall.exe' = Get-SetupDigest $package.Remove
        'Wizard.xaml' = Get-SetupDigest (Join-Path $source 'Wizard.xaml')
        'parcel.ico' = Get-SetupDigest (Join-Path $source 'parcel.ico')
    }
    Invoke-SetupCompiler $package
    Assert-SetupImage $package.Setup $package $resources
    $hash = Get-SetupDigest $package.Setup
    $line = "$hash  $filename"
    [IO.File]::WriteAllLines($package.Sums, [string[]]@($line))

    [void][IO.Directory]::CreateDirectory($output)
    $setup = Join-Path $output $filename
    $sums = Join-Path $output 'SHA256SUMS.txt'
    [IO.File]::Move($package.Setup, $setup, $true)
    [IO.File]::Move($package.Sums, $sums, $true)
    if ((Get-SetupDigest $setup) -cne $hash -or
        ![Linq.Enumerable]::SequenceEqual([string[]]@($line), [IO.File]::ReadAllLines($sums))) {
        throw "安装器输出校验失败 $setup"
    }
    Write-Host "已校验 $setup  SHA256 $hash"
} finally {
    if ($lock) { $lock.Dispose() }
    foreach ($path in $package.Zip, $package.Product, $package.Remove, $package.Setup, $package.Sums) {
        [IO.File]::Delete($path)
    }
    [IO.Directory]::Delete($stage)
}
