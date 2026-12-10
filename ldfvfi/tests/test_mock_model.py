import torch
from ldfvfi.testing.mock_model import MockModel, create_mock_model


def test_create_mock_model():
    model = create_mock_model()
    assert isinstance(model, MockModel)
    xt = torch.zeros((1, 3, 16, 5, 4, 4))
    pred = model.predict_v(xt, torch.tensor([0.5]), None, None)
    assert pred.shape == xt.shape


def test_mock_model_tracks_input_resolution():
    model = create_mock_model()
    lq = torch.zeros((1, 3, 60, 240, 130))
    encoded = model.lq_encoder.encode(lq)
    assert encoded.shape[-2:] == (30, 17)
    decoded = model.vae.decode(encoded[:, :, 0, 0])
    assert decoded.shape[-2:] == (240, 136)
