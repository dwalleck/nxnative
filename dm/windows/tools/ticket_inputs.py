"""Source pins for the external forest-8h-01 TicketFour fixtures, not the integration renderer."""
from hashlib import sha256
import json

# The replay control and observer both use builds/TicketFour unchanged. Only the
# replay candidate layers extension-4h-01/alias-next on top of that source tree.
TICKET_FOUR_IDENTITY = 'd4a97ebf9e118c3d98243d753b739a6974e67fec6866def599bc42b458c357eb'
TICKET_FOUR_SOURCE = 'ba0f7ca68c796c5b282eeb614d60f2faf814c23e47045ac7b87845550f704c33'
REPLAY_OVERLAY = '0a1e1ea362b4ade64bcc854bf2fc6c4bcc5c22a4a23682188a66aa5676d9386f'
REPLAY_RECIPE = 'f84affad9fd2986622d123a5a82b4b58c74727fdd326ff6d3610fa95b7799e3d'


def pinned_bytes(path, expected, hint):
    try:
        body = path.read_bytes()
    except OSError as error:
        raise ValueError(f'{hint}: {error}') from error
    if sha256(body).hexdigest() != expected:
        raise ValueError(f'{hint}: SHA-256 mismatch for {path} (expected {expected})')
    return body


def read_ticket_four(parent, selector):
    hint = f'expected archived forest-8h-01/builds/TicketFour; set {selector}, not the integration checkout'
    identity = json.loads(pinned_bytes(parent / 'identity.json', TICKET_FOUR_IDENTITY, hint))
    manifest = pinned_bytes(parent / 'source.sha256', TICKET_FOUR_SOURCE, hint)
    return identity, manifest
