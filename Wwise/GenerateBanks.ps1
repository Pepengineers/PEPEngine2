param(
	[string]$WwiseRoot = $env:WWISEROOT
)

$ErrorActionPreference = 'Stop'
$version = '2025.1.5.9095'
if (!$WwiseRoot)
{
	$WwiseRoot = "C:\Audiokinetic\Wwise$version"
}

$console = Join-Path $WwiseRoot 'Authoring/x64/Release/bin/WwiseConsole.exe'
if (!(Test-Path -LiteralPath $console) -or (Get-Item -LiteralPath $console).VersionInfo.FileVersion -ne $version)
{
	throw "Expected WwiseConsole $version at '$console'. Specify -WwiseRoot to override the installation path."
}

$project = Join-Path $PSScriptRoot 'PEPEngine2.wproj'
$output = Join-Path $PSScriptRoot 'GeneratedSoundBanks/Windows'
$destination = Join-Path (Split-Path -Parent $PSScriptRoot) 'Assets/Audio/Windows'

& $console generate-soundbank $project --platform Windows --bank AudioTest
if ($LASTEXITCODE -ne 0)
{
	throw "WwiseConsole exited with code $LASTEXITCODE. Check the generation log above before replacing banks."
}

$info = Get-Content -LiteralPath (Join-Path $output 'AudioTest.json') -Raw | ConvertFrom-Json
$bank = $info.SoundBanksInfo.SoundBanks | Where-Object ShortName -eq 'AudioTest'
# Check every playback and positioning branch against the event's source WAV.
function Get-EventMediaIds($node)
{
	foreach ($media in $node.MediaRefs)
	{
		$media.Id
	}
	foreach ($child in $node.Children)
	{
		Get-EventMediaIds $child
	}
}

foreach ($name in 'Global', 'Fire', 'Stream', 'Waves')
{
	$event = $bank.Events | Where-Object Name -eq "Play_$name"
	if (!$event)
	{
		throw "Missing event 'Play_$name' in AudioTest."
	}
	$ids = @(
		Get-EventMediaIds $event
		foreach ($branch in $event.SwitchContainers)
		{
			Get-EventMediaIds $branch
		}
	)
	$expected = $bank.Media | Where-Object ShortName -eq "$name.wav"
	if (!$ids.Count -or ($ids | Where-Object { $_ -notin $expected.Id }))
	{
		throw "Expected only '$name.wav' for 'Play_$name' in AudioTest."
	}
}
foreach ($parameter in 'PEPE_Distance', 'PEPE_PitchCents')
{
	if ($parameter -notin $bank.GameParameters.Name)
	{
		throw "Missing game parameter '$parameter' in AudioTest."
	}
}
foreach ($group in 'PEPE_Playback', 'PEPE_Position')
{
	if ($group -notin $bank.SwitchGroups.Name)
	{
		throw "Missing switch group '$group' in AudioTest."
	}
}
if (!$bank.Media -or ($bank.Media | Where-Object Location -ne 'Memory'))
{
	throw 'AudioTest must contain embedded media only.'
}

$files = foreach ($name in 'Init.bnk', 'AudioTest.bnk')
{
	$file = Get-Item -LiteralPath (Join-Path $output $name)
	if (!$file.Length)
	{
		throw "Empty bank '$file'."
	}
	$file
}
$files | Copy-Item -Destination $destination -Force
Write-Output "Installed Init.bnk and AudioTest.bnk in $destination."

