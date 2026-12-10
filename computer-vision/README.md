# Computer Vision Putt Tracker (OpenCV)

`putt_tracker.py` processes an iPhone camera feed of the green:

1. A homography warps the camera view into a top-down view of the green
2. The ball is detected each frame and tracked with a Kalman filter
3. A putt state machine detects when the putt ends and saves the ball's path
4. Projector mode transforms the trace to the projector's perspective and draws it on the green

The phone app reports "putt ended" to the main board, which combines it with the load cell to score the putt.

```bash
pip install opencv-python numpy
python putt_tracker.py --source 0 --calibrate     # click the 4 green corners, then the cup
python putt_tracker.py --source 0 --calib-proj    # align the projector to the green
python putt_tracker.py --source 0                 # run
```

`index12_5.html` and `index_proj.html` are browser versions of the tracker and projector display.
