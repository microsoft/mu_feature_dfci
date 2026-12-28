# @file
#
# Verify a signed DFCI provisioning packet.
#
# Copyright (c) Microsoft Corporation.
# SPDX-License-Identifier: BSD-2-Clause-Patent

import argparse
import logging
import struct
from io import BytesIO
from pathlib import Path

from cryptography import x509
from cryptography.exceptions import InvalidSignature, UnsupportedAlgorithm
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec, padding, rsa
from Data.CertProvisioningVariable import CertProvisioningApplyVariable
from edk2toollib.uefi.wincert import WinCertUefiGuid
from pyasn1.codec.der.decoder import decode
from pyasn1.codec.der.encoder import encode
from pyasn1.error import PyAsn1Error
from pyasn1.type import univ
from pyasn1_modules import rfc2315

DIGEST_ALGORITHMS = {
    univ.ObjectIdentifier("1.3.14.3.2.26"): hashes.SHA1,
    univ.ObjectIdentifier("2.16.840.1.101.3.4.2.1"): hashes.SHA256,
    univ.ObjectIdentifier("2.16.840.1.101.3.4.2.2"): hashes.SHA384,
    univ.ObjectIdentifier("2.16.840.1.101.3.4.2.3"): hashes.SHA512,
}
MESSAGE_DIGEST = univ.ObjectIdentifier("1.2.840.113549.1.9.4")
MAX_CHAIN_DEPTH = 10


def load_certificate(cert: bytes, label: str) -> x509.Certificate:
    """Load a DER-encoded X.509 certificate.

    Args:
        cert: DER-encoded certificate data.
        label: Name used to identify the certificate in errors.

    Returns:
        The parsed certificate.

    Raises:
        ValueError: If the data is not exactly one DER-encoded certificate.
    """
    try:
        return x509.load_der_x509_certificate(cert)
    except ValueError as exc:
        raise ValueError(f"{label} must be a DER-encoded X.509 certificate") from exc


def parse_signed_data(signature: WinCertUefiGuid, label: str) -> rfc2315.SignedData:
    """Decode the detached PKCS#7 SignedData from a WIN_CERTIFICATE_UEFI_GUID.

    Args:
        signature: UEFI GUID certificate containing PKCS#7 signature data.
        label: Name used to identify the signature in errors.

    Returns:
        The decoded SignedData structure.

    Raises:
        ValueError: If the signature is malformed or contains attached content.
    """
    raw = bytes(signature.CertData)
    try:
        wrapper, trailing = decode(raw, asn1Spec=rfc2315.ContentInfo())
    except PyAsn1Error:
        # SignTool emits raw SignedData without a ContentInfo wrapper.
        pass
    else:
        if trailing or wrapper["contentType"] != rfc2315.signedData or not wrapper["content"].hasValue():
            raise ValueError(f"{label} is not PKCS#7 SignedData")
        raw = wrapper["content"].asOctets()

    try:
        signed_data, trailing = decode(raw, asn1Spec=rfc2315.SignedData())
    except PyAsn1Error as exc:
        raise ValueError(f"{label} is not PKCS#7 SignedData") from exc
    if trailing or signed_data["contentInfo"]["content"].hasValue() or not signed_data["signerInfos"]:
        raise ValueError(f"{label} must contain a detached signature")
    return signed_data


def is_issued_by(cert: x509.Certificate, issuer: x509.Certificate) -> bool:
    """Check whether a certificate was signed by a CA certificate.

    Args:
        cert: Certificate whose signature is checked.
        issuer: Candidate issuing certificate.

    Returns:
        ``True`` if ``issuer`` has CA basic constraints, permits certificate
        signing if key usage is present, and directly issued ``cert``.
    """
    try:
        if not issuer.extensions.get_extension_for_class(x509.BasicConstraints).value.ca:
            return False
    except x509.ExtensionNotFound:
        return False
    try:
        if not issuer.extensions.get_extension_for_class(x509.KeyUsage).value.key_cert_sign:
            return False
    except x509.ExtensionNotFound:
        pass
    try:
        cert.verify_directly_issued_by(issuer)
    except (ValueError, TypeError, InvalidSignature, UnsupportedAlgorithm):
        return False
    return True


def verify_chain(signer: x509.Certificate, intermediates: list[x509.Certificate],
                 trust: x509.Certificate, label: str) -> None:
    """Verify that a signer certificate chains to the trust anchor.

    The trust anchor may be any certificate in the chain, including the signer.
    Validity periods and extended key usages are not checked, matching firmware.

    Args:
        signer: Certificate that produced the signature.
        intermediates: Untrusted certificates embedded in the signature.
        trust: Trusted certificate.
        label: Name used to identify the signature in errors.

    Raises:
        ValueError: If no chain from ``signer`` to ``trust`` can be built.
    """
    cert = signer
    used = {signer}
    for _ in range(MAX_CHAIN_DEPTH):
        if cert == trust or is_issued_by(cert, trust):
            return
        cert = next((c for c in intermediates if c not in used and is_issued_by(cert, c)), None)
        if cert is None:
            break
        used.add(cert)
    raise ValueError(f"{label} signer does not chain to the signing certificate")


def signed_bytes(signer_info: rfc2315.SignerInfo, content: bytes, hash_algorithm: hashes.HashAlgorithm,
                 label: str) -> bytes:
    """Return the bytes covered by a PKCS#7 signer's signature.

    Args:
        signer_info: Signer whose signature is being verified.
        content: Detached content covered by the signature.
        hash_algorithm: Digest algorithm declared by the signer.
        label: Name used to identify the signature in errors.

    Returns:
        ``content`` when there are no authenticated attributes; otherwise the
        DER-encoded authenticated attributes.

    Raises:
        ValueError: If the authenticated message digest does not match ``content``.
    """
    attributes = signer_info["authenticatedAttributes"]
    if not attributes.hasValue():
        return content

    digests = [value for attribute in attributes if attribute["type"] == MESSAGE_DIGEST
               for value in attribute["values"]]
    if len(digests) != 1:
        raise ValueError(f"{label} must contain one message digest attribute")
    digest, trailing = decode(digests[0], asn1Spec=univ.OctetString())
    hasher = hashes.Hash(hash_algorithm)
    hasher.update(content)
    if trailing or digest.asOctets() != hasher.finalize():
        raise ValueError(f"{label} message digest does not match the package")

    # Authenticated attributes are signed as a SET OF, not with their [0] IMPLICIT tag.
    encoded = bytearray(encode(attributes))
    encoded[0] = 0x31
    return bytes(encoded)


def verify_signature(signature: WinCertUefiGuid, content: bytes, trust: x509.Certificate, label: str) -> None:
    """Verify detached PKCS#7 SignedData using the supplied trust anchor.

    Every signer must verify and chain to ``trust``, matching firmware's use of
    PKCS7_verify.

    Args:
        signature: UEFI GUID certificate containing the detached signature.
        content: Bytes covered by the signature.
        trust: Trusted certificate.
        label: Name used in log messages and errors.

    Raises:
        ValueError: If the signature is malformed, uses an unsupported algorithm,
            does not match ``content``, or does not chain to ``trust``.
    """
    signed_data = parse_signed_data(signature, label)
    certs = []
    for choice in signed_data["certificates"]:
        if choice.getName() == "certificate":
            certs.append(load_certificate(encode(choice["certificate"]), f"{label} certificate"))

    for signer_info in signed_data["signerInfos"]:
        issuer_serial = signer_info["issuerAndSerialNumber"]
        issuer = encode(issuer_serial["issuer"])
        serial = int(issuer_serial["serialNumber"])
        signer = next((c for c in certs if c.serial_number == serial
                       and c.issuer.public_bytes() == issuer), None)
        if signer is None:
            raise ValueError(f"{label} signer certificate is missing")

        hash_type = DIGEST_ALGORITHMS.get(signer_info["digestAlgorithm"]["algorithm"])
        if hash_type is None:
            raise ValueError(f"{label} uses an unsupported digest algorithm")
        hash_algorithm = hash_type()
        data = signed_bytes(signer_info, content, hash_algorithm, label)
        encrypted_digest = signer_info["encryptedDigest"].asOctets()

        key = signer.public_key()
        try:
            if isinstance(key, rsa.RSAPublicKey):
                key.verify(encrypted_digest, data, padding.PKCS1v15(), hash_algorithm)
            elif isinstance(key, ec.EllipticCurvePublicKey):
                key.verify(encrypted_digest, data, ec.ECDSA(hash_algorithm))
            else:
                raise ValueError(f"{label} uses an unsupported signer key type")
        except InvalidSignature as exc:
            raise ValueError(f"{label} signature does not match the package") from exc

        verify_chain(signer, certs, trust, label)
    logging.info("%s verified", label)


def verify_package(package_path: Path, cert_path: Path) -> None:
    """Validate a DFCI provisioning package and verify its signatures.

    Args:
        package_path: Path to the signed provisioning package.
        cert_path: Path to the trusted DER-encoded X.509 signing certificate.

    Raises:
        ValueError: If the package or either certificate is invalid or a signature fails.
        OSError: If an input file cannot be read.
    """
    trust = load_certificate(cert_path.read_bytes(), "Signing certificate")
    data = package_path.read_bytes()
    with BytesIO(data) as stream:
        try:
            packet = CertProvisioningApplyVariable(stream)
        except Exception as exc:
            raise ValueError(f"Invalid provisioning packet: {exc}") from exc
        if stream.tell() != len(data):
            raise ValueError("Unexpected data after the package signature")
    if not isinstance(packet.Signature, WinCertUefiGuid):
        raise ValueError("Missing PKCS#7 package signature")

    if packet.TrustedCert is not None:
        if not isinstance(packet.TestSignature, WinCertUefiGuid):
            raise ValueError("Missing PKCS#7 test signature")
        cert = bytes(packet.TrustedCert)
        verify_signature(packet.TestSignature, cert, load_certificate(cert, "Provisioned certificate"),
                         "Test signature")

    signed_data = bytearray(data[:-packet.Signature.Hdr_dwLength])
    # The generator writes the session ID after signing the package.
    session_offset = 14 if packet.HeaderVersion == packet.VERSION_V1 else 8
    struct.pack_into("<I", signed_data, session_offset, 0)
    verify_signature(packet.Signature, bytes(signed_data), trust, "Package signature")


def main() -> int:
    """Parse command-line arguments and verify the requested DFCI package.

    Returns:
        ``0`` if verification succeeds, ``1`` if package data is rejected, or ``2``
        if a required file cannot be read.
    """
    parser = argparse.ArgumentParser(description="Verify a signed DFCI provisioning packet")
    parser.add_argument("-v", "--verbose", action="store_true", help="Show each verified signature")
    parser.add_argument("package", type=Path, help="Signed DFCI provisioning packet")
    parser.add_argument("signing_cert", type=Path, help="Trusted DER-encoded X.509 certificate")
    args = parser.parse_args()
    logging.basicConfig(format="%(message)s", level=logging.INFO if args.verbose else logging.WARNING)

    try:
        verify_package(args.package, args.signing_cert)
    except (ValueError, struct.error, PyAsn1Error, UnsupportedAlgorithm, x509.InvalidVersion) as exc:
        logging.error("DFCI package rejected: %s", str(exc) or "invalid packet data")
        return 1
    except OSError as exc:
        logging.error("Unable to verify DFCI package: %s", exc)
        return 2

    print("DFCI package verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
