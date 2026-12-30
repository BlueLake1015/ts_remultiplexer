#!/usr/bin/env python3
"""Writes the projects in vs/ and both Visual Studio solutions. Run it after adding or removing
a source file; everything else is set by hand in vs/common.props and vs/qt.props.

usage: gen_vs_projects.py [--check]     --check: only tells whether they are up to date
"""
import pathlib
import sys
import uuid

root = pathlib.Path(__file__).resolve().parent.parent
space = uuid.UUID('b5a7a0f6-6f0e-4d0b-9a51-7473726d7578')


def guid(name):
    return '{%s}' % str(uuid.uuid5(space, name)).upper()


def files(*patterns):
    return sorted(p.relative_to(root).as_posix() for x in patterns for p in root.glob(x))


def win(path):
    return '..\\' + path.replace('/', '\\')


MBED = {'AdditionalIncludeDirectories': r'$(TsrRoot)third_party\mbedtls\include;$(TsrRoot)third_party', 'PreprocessorDefinitions': 'MBEDTLS_USER_CONFIG_FILE="mbedtls_user_config.h"'}
ENGINE = {'AdditionalIncludeDirectories': r'$(TsrRoot)engine\include'}
LIBS = {'AdditionalDependencies': 'ws2_32.lib;iphlpapi.lib;crypt32.lib;bcrypt.lib;winmm.lib;psapi.lib;advapi32.lib'}
web = files('web/*.html', 'web/*.js', 'web/*.css', 'web/*.svg')


def both(a, b, **more):
    return {**{k: ';'.join(x[k] for x in (a, b) if k in x) for k in {**a, **b}}, **more}


# The order is that of the solution; the first project starts with F5.
projects = {
    'tsremux-desktop': dict(kind='Application', files=files('desktop/*.cpp', 'desktop/*.h', 'desktop/*.rc', 'desktop/*.ico'), needs=['tsremux', 'tsr_mbedtls'],
                            sheets=['qt.props'], charset='Unicode', cl=ENGINE, link={'SubSystem': 'Windows', **LIBS}),
    'tsremuxd': dict(kind='Application', files=files('service/*.c'), needs=['tsremux', 'tsr_mbedtls'], cl=ENGINE, link={'SubSystem': 'Console', **LIBS},
                     debug={'LocalDebuggerCommandArguments': '--data "$(OutDir)data"', 'LocalDebuggerWorkingDirectory': '$(OutDir)'}),
    'tsremux': dict(kind='StaticLibrary', folder='Libraries', files=files('engine/**/*.c', 'engine/**/*.h') + web, embed=True,
                    cl=both(ENGINE, MBED, DisableSpecificWarnings='4018;4146;4200;4244;4267;4334')),
    'tsr_mbedtls': dict(kind='StaticLibrary', folder='Libraries', files=files('third_party/*.h', 'third_party/mbedtls/library/*.c'), cl={**MBED, 'WarningLevel': 'Level1'}),
    'tsr_unit': dict(kind='Application', folder='Tests', files=files('tests/unit/*.c', 'tests/unit/*.h'), needs=['tsremux', 'tsr_mbedtls'],
                     cl=both({'AdditionalIncludeDirectories': r'$(TsrRoot)engine\src'}, both(ENGINE, MBED)), link={'SubSystem': 'Console', **LIBS}),
    'test_cipher': dict(kind='DynamicLibrary', folder='Tests', files=files('tests/integration/*.c'), cl=ENGINE),
}
for name, p in projects.items():
    p['name'] = name
HEAD = '<?xml version="1.0" encoding="utf-8"?>\n'
XMLNS = 'xmlns="http://schemas.microsoft.com/developer/msbuild/2003"'
CONFIGS = ('Debug', 'Release')


def moc(path):
    return path.startswith('desktop/') and path.endswith('.h') and 'Q_OBJECT' in (root / path).read_text(encoding='utf-8')


def item(path):
    if moc(path):
        return 'CustomBuild'
    return {'.c': 'ClCompile', '.cpp': 'ClCompile', '.h': 'ClInclude', '.rc': 'ResourceCompile', '.ico': 'Image'}.get(pathlib.PurePath(path).suffix, 'None')


def settings(tag, values):
    lines = ''.join('      <%s>%s;%%(%s)</%s>\n' % (k, v, k, k) if ';' in v or k in ('AdditionalIncludeDirectories', 'PreprocessorDefinitions') else '      <%s>%s</%s>\n' % (k, v, k)
                    for k, v in values.items())
    return '    <%s>\n%s    </%s>\n' % (tag, lines, tag) if values else ''


def project(p):
    items = ''
    for k in ('CustomBuild', 'ClInclude', 'ClCompile', 'ResourceCompile', 'Image', 'None'):
        lines = ''.join('    <%s Include="%s" />\n' % (k, win(f)) for f in p['files'] if item(f) == k)
        if k == 'CustomBuild' and p.get('embed'):
            lines += r'''    <CustomBuild Include="embed.ps1">
      <Message>Embedding the web pages</Message>
      <Command>powershell -NoProfile -ExecutionPolicy Bypass -File "%(FullPath)" -Dir "$(TsrRoot)web" -Out "$(IntDir)web_files.c"</Command>
      <Outputs>$(IntDir)web_files.c</Outputs>
''' + '      <AdditionalInputs>%s</AdditionalInputs>\n    </CustomBuild>\n' % ';'.join(map(win, web))
        if k == 'ClCompile':
            lines += ''.join('    <ClCompile Include="$(IntDir)moc_%s.cpp" />\n' % pathlib.PurePath(f).stem for f in p['files'] if moc(f))
            if p.get('embed'):
                lines += '    <ClCompile Include="$(IntDir)web_files.c" />\n'
        if lines:
            items += '  <ItemGroup>\n%s  </ItemGroup>\n' % lines
    if p.get('needs'):
        items += '  <ItemGroup>\n%s  </ItemGroup>\n' % ''.join(
            '    <ProjectReference Include="%s.vcxproj">\n      <Project>%s</Project>\n    </ProjectReference>\n' % (n, guid(n)) for n in p['needs'])
    configs = ''.join('    <ProjectConfiguration Include="%s|x64">\n      <Configuration>%s</Configuration>\n      <Platform>x64</Platform>\n    </ProjectConfiguration>\n' % (c, c) for c in CONFIGS)
    sheets = ''.join('    <Import Project="%s" />\n' % s for s in ['common.props'] + p.get('sheets', []))
    debug = ''.join('    <%s>%s</%s>\n' % (k, v, k) for k, v in p.get('debug', {}).items())
    return HEAD + f'''<Project DefaultTargets="Build" {XMLNS}>
  <ItemGroup Label="ProjectConfigurations">
{configs}  </ItemGroup>
  <PropertyGroup Label="Globals">
    <VCProjectVersion>17.0</VCProjectVersion>
    <Keyword>Win32Proj</Keyword>
    <ProjectGuid>{guid(p['name'])}</ProjectGuid>
    <RootNamespace>{p['name'].replace('-', '_')}</RootNamespace>
    <WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />
  <!-- The compiler of the Visual Studio that opens the project: v143 in 2022, v145 in 2026 -->
  <PropertyGroup Label="Configuration">
    <ConfigurationType>{p['kind']}</ConfigurationType>
    <PlatformToolset>$(DefaultPlatformToolset)</PlatformToolset>
    <CharacterSet>{p.get('charset', 'MultiByte')}</CharacterSet>
    <UseDebugLibraries Condition="'$(Configuration)'=='Debug'">true</UseDebugLibraries>
    <UseDebugLibraries Condition="'$(Configuration)'=='Release'">false</UseDebugLibraries>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />
  <ImportGroup Label="PropertySheets">
    <Import Project="$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props" Condition="exists('$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props')" Label="LocalAppDataPlatform" />
{sheets}  </ImportGroup>
{"  <PropertyGroup>" + chr(10) + debug + "  </PropertyGroup>" + chr(10) if debug else ""}  <ItemDefinitionGroup>
{settings('ClCompile', p['cl'])}{settings('Link', p.get('link', {}))}  </ItemDefinitionGroup>
{items}  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />
</Project>
'''


def folder(p, path):
    """Where the Solution Explorer shows a file: the engine by its directories, the rest by kind."""
    if path.startswith(('engine/', 'web/')):
        return '\\'.join(path.split('/')[:-1]).replace('engine\\src\\', '').replace('engine\\', '')
    return {'.c': 'Source Files', '.cpp': 'Source Files', '.h': 'Header Files'}.get(pathlib.PurePath(path).suffix, 'Resource Files')


def filters(p):
    used = {folder(p, f) for f in p['files']}
    used |= {f.rsplit('\\', i)[0] for f in used for i in range(1, f.count('\\') + 1)}
    head = ''.join('    <Filter Include="%s">\n      <UniqueIdentifier>%s</UniqueIdentifier>\n    </Filter>\n' % (f, guid('filter ' + f).lower()) for f in sorted(used))
    items = ''.join('    <%s Include="%s">\n      <Filter>%s</Filter>\n    </%s>\n' % (item(f), win(f), folder(p, f), item(f)) for f in p['files'])
    if p.get('embed'):
        items += '    <CustomBuild Include="embed.ps1">\n      <Filter>web</Filter>\n    </CustomBuild>\n'
    return HEAD + '<Project ToolsVersion="4.0" %s>\n  <ItemGroup>\n%s  </ItemGroup>\n  <ItemGroup>\n%s  </ItemGroup>\n</Project>\n' % (XMLNS, head, items)


def solution(studio, exact):
    cpp, directory = '{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}', '{2150E333-8FDC-42A3-9474-1A3956D46DE8}'
    t = '\nMicrosoft Visual Studio Solution File, Format Version 12.00\n# Visual Studio Version %s\nVisualStudioVersion = %s\nMinimumVisualStudioVersion = 17.0.31903.59\n' % (studio, exact)
    for n in projects:
        t += 'Project("%s") = "%s", "vs\\%s.vcxproj", "%s"\nEndProject\n' % (cpp, n, n, guid(n))
    for f in sorted({p['folder'] for p in projects.values() if 'folder' in p}):
        t += 'Project("%s") = "%s", "%s", "%s"\nEndProject\n' % (directory, f, f, guid('folder ' + f))
    t += 'Global\n\tGlobalSection(SolutionConfigurationPlatforms) = preSolution\n' + ''.join('\t\t%s|x64 = %s|x64\n' % (c, c) for c in CONFIGS)
    t += '\tEndGlobalSection\n\tGlobalSection(ProjectConfigurationPlatforms) = postSolution\n'
    t += ''.join('\t\t%s.%s|x64.%s = %s|x64\n' % (guid(n), c, what, c) for n in projects for c in CONFIGS for what in ('ActiveCfg', 'Build.0'))
    t += '\tEndGlobalSection\n\tGlobalSection(SolutionProperties) = preSolution\n\t\tHideSolutionNode = FALSE\n\tEndGlobalSection\n\tGlobalSection(NestedProjects) = preSolution\n'
    t += ''.join('\t\t%s = %s\n' % (guid(n), guid('folder ' + p['folder'])) for n, p in projects.items() if 'folder' in p)
    return t + '\tEndGlobalSection\n\tGlobalSection(ExtensibilityGlobals) = postSolution\n\t\tSolutionGuid = %s\n\tEndGlobalSection\nEndGlobal\n' % guid('solution')


want = {'TsRemultiplexer_vs2022.sln': solution('17', '17.14.36015.10'), 'TsRemultiplexer_vs2026.sln': solution('18', '18.0.11205.157')}
for name, p in projects.items():
    want['vs/%s.vcxproj' % name] = project(p)
    want['vs/%s.vcxproj.filters' % name] = filters(p)
check = '--check' in sys.argv
stale = []
for name, text in want.items():
    data = b'\xef\xbb\xbf' + text.replace('\n', '\r\n').encode()
    path = root / name
    if not path.exists() or path.read_bytes().replace(b'\r\n', b'\n') != data.replace(b'\r\n', b'\n'):  # git may have changed the line ends
        stale.append(name)
        if not check:
            path.write_bytes(data)
stale += ['%s (not needed any more)' % f for f in files('vs/*.vcxproj', 'vs/*.filters') if f not in want]
if check and stale:
    sys.exit('Not up to date, run tools/gen_vs_projects.py:\n  ' + '\n  '.join(stale))
print('\n'.join(stale) or 'Up to date')
