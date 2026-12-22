#!/usr/bin/env python3
"""Verify and publish a built Driscord WebRTC binary SDK tarball to an OCI registry."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tarfile
import tempfile
import urllib.parse
import urllib.request
import zipfile

ARTIFACT = os.environ.get("DRISCORD_OCI_ARTIFACT_TYPE", "application/vnd.driscord.artifact.v1")
META_ARTIFACT = os.environ.get("DRISCORD_OCI_META_ARTIFACT_TYPE", "application/vnd.driscord.artifact.meta.v1")
MANIFEST = "application/vnd.oci.image.manifest.v1+json"
OUT_NAMES = {
    "linux": "driscord-release",
    "windows": "driscord-release-win",
    "mac": "driscord-release-mac",
    "android": "driscord-release-android",
}
BUILTINS_NAMES = {
    "linux": None,
    "windows": "clang_rt.builtins-x86_64.lib",
    "mac": "libclang_rt.osx.a",
    "android": "libclang_rt.builtins-aarch64-android.a",
}
ANDROID_REQUIRED_JAVA_CLASSES = (
    "org/webrtc/audio/JavaAudioDeviceModuleJni.class",
    "org/webrtc/audio/WebRtcAudioRecordJni.class",
    "org/webrtc/audio/WebRtcAudioTrackJni.class",
    "org/jni_zero/GEN_JNI.class",
    "J/N.class",
    "org/jni_zero/JniStaticTestMocker.class",
)


def sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def request(url: str, *, data=None, method=None, content_type=None):
    headers = {"Accept": MANIFEST}
    if content_type:
        headers["Content-Type"] = content_type
    if hasattr(data, "fileno"):
        headers["Content-Length"] = str(os.fstat(data.fileno()).st_size)
    return urllib.request.build_opener(urllib.request.ProxyHandler({})).open(
        urllib.request.Request(url, data=data, method=method, headers=headers),
        timeout=600,
    )


def inspect_sdk(sdk: Path, target: str) -> dict:
    out = sdk / "src/out" / OUT_NAMES[target]
    archive_name = "webrtc.lib" if target == "windows" else "libwebrtc.a"
    archive_path = out / "obj" / archive_name
    if not archive_path.is_file():
        raise RuntimeError(f"SDK archive missing: {archive_path}")
    headers = [
        "api/peer_connection_interface.h",
        "third_party/abseil-cpp/absl/types/span.h",
        "third_party/boringssl/src/include/openssl/curve25519.h",
        "third_party/libyuv/include/libyuv/convert.h",
        "third_party/opus/src/include/opus.h",
    ]
    if target == "android":
        headers.append("third_party/jni_zero/jni_zero.h")
    for header in headers:
        if not (sdk / "src" / header).is_file():
            raise RuntimeError(f"SDK header missing: {sdk}/src/{header}")
    if not (out / "args.gn").is_file():
        raise RuntimeError(f"SDK args.gn missing: {out / 'args.gn'}")

    archive_digest = sha256(archive_path)
    expected_lines = [f"{archive_digest}  {archive_name}"]
    meta = {"archive_sha256": archive_digest}

    if target == "android":
        jar_path = out / "libwebrtc.jar"
        if not jar_path.is_file():
            raise RuntimeError(f"SDK Java archive missing: {jar_path}")
        with zipfile.ZipFile(jar_path) as archive_file:
            missing = sorted(set(ANDROID_REQUIRED_JAVA_CLASSES) - set(archive_file.namelist()))
        if missing:
            raise RuntimeError(f"SDK Java classes missing: {', '.join(missing)}")
        jar_digest = sha256(jar_path)
        expected_lines.append(f"{jar_digest}  libwebrtc.jar")
        meta["jar_sha256"] = jar_digest

    builtins_name = BUILTINS_NAMES[target]
    if builtins_name:
        builtins_path = out / "obj" / builtins_name
        if not builtins_path.is_file():
            raise RuntimeError(f"SDK builtins missing: {builtins_path}")
        builtins_digest = sha256(builtins_path)
        expected_lines.append(f"{builtins_digest}  {builtins_name}")
        meta["builtins_sha256"] = builtins_digest

    checksums_file = out / "driscord-sdk.sha256"
    actual_checksums = checksums_file.read_text().strip()
    expected_checksums = "\n".join(expected_lines)
    if actual_checksums != expected_checksums:
        raise RuntimeError(f"SDK checksum file mismatch: {checksums_file}")

    revision = (out / "driscord-sdk-revision").read_text().strip()
    meta["revision"] = revision
    return meta


def upload_blob(registry: str, path: Path, media_type: str) -> dict:
    digest = "sha256:" + sha256(path)
    with request(f"{registry}/blobs/uploads/", data=b"", method="POST") as response:
        location = urllib.parse.urljoin(registry + "/", response.headers["Location"])
    if urllib.parse.urlsplit(location).netloc != urllib.parse.urlsplit(registry).netloc:
        raise RuntimeError("Registry upload redirected to another host")
    location += ("&" if "?" in location else "?") + urllib.parse.urlencode({"digest": digest})
    with path.open("rb") as stream, request(
        location, data=stream, method="PUT", content_type="application/octet-stream"
    ):
        pass
    return {"mediaType": media_type, "digest": digest, "size": path.stat().st_size}


def publish_artifact(registry: str, tag: str, payload: Path, *,
                     artifact_type: str, layer_media_type: str) -> None:
    config = payload.with_name(payload.name + ".config.json")
    config.write_text("{}")
    try:
        manifest = {
            "schemaVersion": 2,
            "mediaType": MANIFEST,
            "artifactType": artifact_type,
            "config": upload_blob(registry, config, "application/vnd.oci.empty.v1+json"),
            "layers": [upload_blob(registry, payload, layer_media_type)],
        }
        with request(
            f"{registry}/manifests/{tag}",
            data=json.dumps(manifest).encode(),
            method="PUT",
            content_type=MANIFEST,
        ):
            pass
    finally:
        config.unlink(missing_ok=True)


def publish(registry: str, tag: str, archive: Path) -> None:
    publish_artifact(
        registry,
        tag,
        archive,
        artifact_type=ARTIFACT,
        layer_media_type="application/vnd.oci.image.layer.v1.tar+gzip",
    )


def publish_metadata(registry: str, target: str, revision: str, result: dict) -> str:
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise RuntimeError(f"Invalid SDK revision for metadata tag: {revision!r}")
    meta_tag = f"webrtc-sdk-rev-{target}-{revision}"
    with tempfile.TemporaryDirectory(prefix=".meta-sdk-") as tmp_dir:
        meta_path = Path(tmp_dir) / "meta.json"
        meta_path.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        publish_artifact(
            registry,
            meta_tag,
            meta_path,
            artifact_type=META_ARTIFACT,
            layer_media_type="application/json",
        )
    return meta_tag


def inspect_tarball(tarball: Path, target: str) -> dict:
    with tempfile.TemporaryDirectory(prefix=".verify-sdk-") as tmp_dir:
        tmp = Path(tmp_dir)
        with tarfile.open(tarball) as packed:
            packed.extractall(tmp, filter="data")
        sdk_dir = tmp / "google-webrtc-sdk"
        if not sdk_dir.is_dir():
            raise RuntimeError(f"Tarball {tarball} does not contain top-level google-webrtc-sdk/")
        return inspect_sdk(sdk_dir, target)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, choices=sorted(OUT_NAMES))
    parser.add_argument("--sdk-dir", type=Path, default=None,
                        help="Optional built SDK directory to cross-check against the tarball")
    parser.add_argument("--tarball", required=True, type=Path)
    parser.add_argument("--registry", default="")
    parser.add_argument("--meta-out", type=Path, default=None)
    args = parser.parse_args()

    meta = inspect_tarball(args.tarball, args.target)
    if args.sdk_dir is not None:
        dir_meta = inspect_sdk(args.sdk_dir, args.target)
        if dir_meta != meta:
            raise RuntimeError(
                f"Tarball {args.tarball} contents do not match --sdk-dir {args.sdk_dir}"
            )
    tarball_digest = sha256(args.tarball)
    tag = f"webrtc-sdk-{args.target}-{tarball_digest}"

    registry = (
        args.registry
        or os.environ.get("DRISCORD_WEBRTC_SDK_REGISTRY", "")
        or os.environ.get("CI_SUPPLY_URL", "")
    ).rstrip("/").removesuffix("/blobs")
    if not registry:
        raise RuntimeError("Set --registry, DRISCORD_WEBRTC_SDK_REGISTRY, or CI_SUPPLY_URL")

    publish(registry, tag, args.tarball)
    entry = {"sha256": tarball_digest, "archive_sha256": meta["archive_sha256"]}
    if "jar_sha256" in meta:
        entry["jar_sha256"] = meta["jar_sha256"]
    if "builtins_sha256" in meta:
        entry["builtins_sha256"] = meta["builtins_sha256"]

    result = {
        "target": args.target,
        "revision": meta["revision"],
        "tag": tag,
        "size": args.tarball.stat().st_size,
        "entry": entry,
    }
    meta_tag = publish_metadata(registry, args.target, meta["revision"], result)
    result["meta_tag"] = meta_tag
    rendered = json.dumps(result, indent=2)
    if args.meta_out:
        args.meta_out.write_text(rendered + "\n")
    print(rendered)


if __name__ == "__main__":
    main()
