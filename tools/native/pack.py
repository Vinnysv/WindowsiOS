"""Wrap the unsigned iOS device executable. Sign only on the user's PC."""
from pathlib import Path
import plistlib, zipfile
from hashlib import sha256
root=Path(__file__).resolve().parents[2]
out=root/"build"/"reference"
app=out/"Payload"/"CPUReference.app"
info=dict(
    CFBundleDisplayName="CPU Reference",CFBundleExecutable="CPUReference",
    CFBundleIdentifier="org.windowsiosbench.cpureference",CFBundleName="CPUReference",
    CFBundlePackageType="APPL",CFBundleShortVersionString="1.2",CFBundleVersion="2",
    CFBundleInfoDictionaryVersion="6.0",MinimumOSVersion="17.0",
    CFBundleSupportedPlatforms=["iPhoneOS"],UIDeviceFamily=[1,2],LSRequiresIPhoneOS=True,
    UILaunchScreen={},UIFileSharingEnabled=True,LSSupportsOpeningDocumentsInPlace=True,
    UIApplicationSceneManifest=dict(UIApplicationSupportsMultipleScenes=False,
        UISceneConfigurations=dict(UIWindowSceneSessionRoleApplication=[
            dict(UISceneConfigurationName="Default",UISceneDelegateClassName="Scene")])))
(app/"Info.plist").write_bytes(plistlib.dumps(info))
(app/"graphics.metal").write_bytes((out/"graphics.metal").read_bytes())
(app/"LICENSE").write_bytes((root/"LICENSE").read_bytes())
ipa=out/"CPU-Reference.ipa"
with zipfile.ZipFile(ipa,"w",compression=zipfile.ZIP_DEFLATED) as z:
    for p in sorted(app.iterdir()):
        z.write(p,p.relative_to(out))
(out/"SHA256.txt").write_text(sha256(ipa.read_bytes()).hexdigest()+"  CPU-Reference.ipa\n")
