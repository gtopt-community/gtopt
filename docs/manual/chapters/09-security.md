# Security

gtopt reads input from many sources (case files, PAMPL constraint files,
solver plugins and parameter files, cut files from earlier runs).  This
chapter describes the controls that keep a run reproducible and its
inputs trustworthy: the path sandbox, signed cut files and their
auditing, case credentials and run certificates, the security-check
profiles, solver plugin trust, the install manifest, and signed run
policies.
