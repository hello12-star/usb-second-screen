# Security Policy

## Local Threat Model

The ADB reverse TCP control and video channels (`127.0.0.1:27183` and `127.0.0.1:27184`) are bound strictly to the loopback interface (`127.0.0.1`) on the Windows host and forwarded exclusively over the local USB ADB session.

- By design, there is **no application-layer authentication or encryption** on these loopback TCP sockets.
- Any local process running under the user's account on the same machine can already access loopback ports and USB devices; therefore, unauthenticated access on `127.0.0.1:27183/27184` is an accepted local threat model and **will not be treated as a security vulnerability**.

## Reporting a Vulnerability

If you discover a security issue outside this local loopback model (for example, memory corruption triggered by malformed packets or privilege escalation), please open a private security advisory or contact the repository maintainers before disclosing publicly.
